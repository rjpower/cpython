/*
  ToDo:

  Get rid of the checker (and also the converters) field in PyCFuncPtrObject and
  StgInfo, and replace them by slot functions in StgInfo.

  think about a buffer-like object (memory? bytes?)

  Should POINTER(c_char) and POINTER(c_wchar) have a .value property?
  What about c_char and c_wchar arrays then?

  Add from_mmap, from_file, from_string metaclass methods.

  Maybe we can get away with from_file (calls read) and with a from_buffer
  method?

  And what about the to_mmap, to_file, to_str(?) methods?  They would clobber
  the namespace, probably. So, functions instead? And we already have memmove...
*/

/*

Name                    methods, members, getsets
==============================================================================

PyCStructType_Type              __new__(), from_address(), __mul__(), from_param()
UnionType_Type                  __new__(), from_address(), __mul__(), from_param()
PyCPointerType_Type             __new__(), from_address(), __mul__(), from_param(), set_type()
PyCArrayType_Type               __new__(), from_address(), __mul__(), from_param()
PyCSimpleType_Type              __new__(), from_address(), __mul__(), from_param()

PyCData_Type
  Struct_Type                   __new__(), __init__()
  PyCPointer_Type               __new__(), __init__(), _as_parameter_, contents
  PyCArray_Type                 __new__(), __init__(), _as_parameter_, __get/setitem__(), __len__()
  Simple_Type                   __new__(), __init__(), _as_parameter_

PyCField_Type

==============================================================================

class methods
-------------

It has some similarity to the byref() construct compared to pointer()
from_address(addr)
    - construct an instance from a given memory block (sharing this memory block)

from_param(obj)
    - typecheck and convert a Python object into a C function call parameter
      The result may be an instance of the type, or an integer or tuple
      (typecode, value[, obj])

instance methods/properties
---------------------------

_as_parameter_
    - convert self into a C function call parameter
      This is either an integer, or a 3-tuple (typecode, value, obj)

functions
---------

sizeof(cdata)
    - return the number of bytes the buffer contains

sizeof(ctype)
    - return the number of bytes the buffer of an instance would contain

byref(cdata)

addressof(cdata)

pointer(cdata)

POINTER(ctype)

bytes(cdata)
    - return the buffer contents as a sequence of bytes (which is currently a string)

*/

/*
 * PyCStructType_Type
 * UnionType_Type
 * PyCPointerType_Type
 * PyCArrayType_Type
 * PyCSimpleType_Type
 *
 * PyCData_Type
 * Struct_Type
 * Union_Type
 * PyCArray_Type
 * Simple_Type
 * PyCPointer_Type
 * PyCField_Type
 *
 */
#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#define Py_VALUE_CORE 1
#include "Python.h"
// windows.h must be included before pycore internal headers
#ifdef MS_WIN32
#  include <windows.h>
#endif

#include "pycore_call.h"          // _PyObject_CallNoArgs()
#include "pycore_ceval.h"         // _Py_EnterRecursiveCall()
#include "pycore_dict.h"          // PyDict_ContainsValue()
#include "pycore_dict.h"          // DICT_WATCHER_MASK
#include "pycore_gc_verify.h"     // _PyGC_RegisterTraceTraverse()
#include "pycore_list.h"          // PyList_AppendValue()
#include "pycore_unicodeobject.h" // _PyUnicode_EqualToASCIIString()
#include "pycore_pyatomic_ft_wrappers.h"
#include "pycore_object.h"
#include "pycore_sliceobject.h"   // PySliceObject
#include "pycore_value.h"         // PyValue_IsNone()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_tuple.h"         // _PyTuple_FromPair
#ifdef MS_WIN32
#  include "pycore_modsupport.h"  // _PyArg_NoKeywords()
#endif


#include <ffi.h>
#ifdef MS_WIN32
#include <malloc.h>
#ifndef IS_INTRESOURCE
#define IS_INTRESOURCE(x) (((size_t)(x) >> 16) == 0)
#endif
#else
#include <dlfcn.h>
#endif
#include "ctypes.h"

#include "pycore_long.h"          // _PyLong_GetZero()
#include "pycore_long_value.h"    // _PyValue_IntAsVoidPtr()
#include "pycore_value_ops.h"     // _PyValue_IsTrue()
#include "pycore_value_slots.h"// _PyValue_FromObjectResult()

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module _ctypes
class _ctypes.CFuncPtr "PyCFuncPtrObject *" "&PyCFuncPtr_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=58e8c99474bc631e]*/

#define clinic_state() (get_module_state_by_class(cls))
#define clinic_state_sub() (get_module_state_by_class(cls->tp_base))
#include "clinic/_ctypes.c.h"
#undef clinic_state
#undef clinic_state_sub

/****************************************************************/

typedef struct {
    PyObject_HEAD
    PyObject *key;
    PyObject *dict;
} DictRemoverObject;

#define _DictRemoverObject_CAST(op)     ((DictRemoverObject *)(op))

static int
_DictRemover_traverse(PyObject *myself, visitproc visit, void *arg)
{
    DictRemoverObject *self = _DictRemoverObject_CAST(myself);
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(self->key);
    Py_VISIT(self->dict);
    return 0;
}

static int
_DictRemover_clear(PyObject *myself)
{
    DictRemoverObject *self = _DictRemoverObject_CAST(myself);
    Py_CLEAR(self->key);
    Py_CLEAR(self->dict);
    return 0;
}

static void
_DictRemover_dealloc(PyObject *myself)
{
    PyTypeObject *tp = Py_TYPE(myself);
    PyObject_GC_UnTrack(myself);
    (void)_DictRemover_clear(myself);
    tp->tp_free(myself);
    Py_DECREF(tp);
}

static PyObject *
_DictRemover_call(PyObject *myself, PyObject *args, PyObject *kw)
{
    DictRemoverObject *self = _DictRemoverObject_CAST(myself);
    if (self->key && self->dict) {
        if (-1 == PyDict_DelValue(self->dict, PyValue_FromObjectBorrow(self->key))) {
            PyErr_FormatUnraisable("Exception ignored while "
                                   "calling _ctypes.DictRemover");
        }
        Py_CLEAR(self->key);
        Py_CLEAR(self->dict);
    }
    Py_RETURN_NONE;
}

PyDoc_STRVAR(dictremover_doc, "deletes a key from a dictionary");

static PyType_Slot dictremover_slots[] = {
    {Py_tp_dealloc, _DictRemover_dealloc},
    {Py_tp_traverse, _DictRemover_traverse},
    {Py_tp_clear, _DictRemover_clear},
    {Py_tp_call, _DictRemover_call},
    {Py_tp_doc, (void *)dictremover_doc},
    {0, NULL},
};

static PyType_Spec dictremover_spec = {
    .name = "_ctypes.DictRemover",
    .basicsize = sizeof(DictRemoverObject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = dictremover_slots,
};

int
PyDict_SetItemProxy(ctypes_state *st, PyObject *dict, PyObject *key, PyObject *item)
{
    PyObject *obj;
    DictRemoverObject *remover;
    PyObject *proxy;
    int result;

    obj = _PyObject_CallNoArgs((PyObject *)st->DictRemover_Type);
    if (obj == NULL)
        return -1;

    remover = (DictRemoverObject *)obj;
    assert(remover->key == NULL);
    assert(remover->dict == NULL);
    remover->key = Py_NewRef(key);
    remover->dict = Py_NewRef(dict);

    proxy = PyWeakref_NewProxy(item, obj);
    Py_DECREF(obj);
    if (proxy == NULL)
        return -1;

    result = PyDict_SetValue(dict, PyValue_FromObjectBorrow(key), PyValue_FromObjectBorrow(proxy));
    Py_DECREF(proxy);
    return result;
}

static int
_PyDict_GetItemProxy(PyObject *dict, PyObject *key, PyObject **presult)
{
    PyValue presult_v;
    int rc = PyDict_GetValue(dict, PyValue_FromObjectBorrow(key), &presult_v);
    *presult = NULL;
    if (rc > 0 && (*presult = _PyValue_AsObjectStealAt(presult_v, BOX_SITE_DICT)) == NULL) {
        rc = -1;
    }
    PyObject *item = *presult;
    if (item && PyWeakref_CheckProxy(item)) {
        rc = PyWeakref_GetRef(item, presult);
        Py_DECREF(item);
    }
    return rc;
}

/******************************************************************/

/*
  Allocate a memory block for a pep3118 format string, filled with
  a suitable PEP 3118 type code corresponding to the given ctypes
  type. Returns NULL on failure, with the error indicator set.

  This produces type codes in the standard size mode (cf. struct module),
  since the endianness may need to be swapped to a non-native one
  later on.
 */
static char *
_ctypes_alloc_format_string_for_type(const char *code, int big_endian)
{
    const char *pep_code = NULL;

    switch (code[0]) {
#if SIZEOF_INT == 2
    case 'i': pep_code = "h"; break;
    case 'I': pep_code = "H"; break;
#elif SIZEOF_INT == 4
    case 'i': pep_code = "i"; break;
    case 'I': pep_code = "I"; break;
#elif SIZEOF_INT == 8
    case 'i': pep_code = "q"; break;
    case 'I': pep_code = "Q"; break;
#else
# error SIZEOF_INT has an unexpected value
#endif /* SIZEOF_INT */
#if SIZEOF_LONG == 4
    case 'l': pep_code = "l"; break;
    case 'L': pep_code = "L"; break;
#elif SIZEOF_LONG == 8
    case 'l': pep_code = "q"; break;
    case 'L': pep_code = "Q"; break;
#else
# error SIZEOF_LONG has an unexpected value
#endif /* SIZEOF_LONG */
#if SIZEOF__BOOL == 1
    case '?': pep_code = "?"; break;
#elif SIZEOF__BOOL == 2
    case '?': pep_code = "H"; break;
#elif SIZEOF__BOOL == 4
    case '?': pep_code = "L"; break;
#elif SIZEOF__BOOL == 8
    case '?': pep_code = "Q"; break;
#else
# error SIZEOF__BOOL has an unexpected value
#endif /* SIZEOF__BOOL */
    default:
        /* The standard-size code is the same as the ctypes one */
        pep_code = code;
        break;
    }

    char *result = PyMem_Malloc(1 + strlen(pep_code) + 1);
    if (result == NULL) {
        PyErr_NoMemory();
        return NULL;
    }

    result[0] = big_endian ? '>' : '<';
    strcpy(result + 1, pep_code);
    return result;
}

/*
  Allocate a memory block for a pep3118 format string, copy prefix (if
  non-null) and suffix into it.  Returns NULL on failure, with the error
  indicator set.  If called with a suffix of NULL the error indicator must
  already be set.
 */
static char *
_ctypes_alloc_format_string(const char *prefix, const char *suffix)
{
    size_t len;
    char *result;

    if (suffix == NULL) {
        assert(PyErr_Occurred());
        return NULL;
    }
    len = strlen(suffix);
    if (prefix)
        len += strlen(prefix);
    result = PyMem_Malloc(len + 1);
    if (result == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    if (prefix)
        strcpy(result, prefix);
    else
        result[0] = '\0';
    strcat(result, suffix);
    return result;
}

/*
  Allocate a memory block for a pep3118 format string, adding
  the given prefix (if non-null), an additional shape prefix, and a suffix.
  Returns NULL on failure, with the error indicator set.  If called with
  a suffix of NULL the error indicator must already be set.
 */
static char *
_ctypes_alloc_format_string_with_shape(int ndim, const Py_ssize_t *shape,
                                       const char *prefix, const char *suffix)
{
    char *new_prefix;
    char *result;
    char buf[32];
    Py_ssize_t prefix_len;
    int k;

    prefix_len = 32 * ndim + 3;
    if (prefix)
        prefix_len += strlen(prefix);
    new_prefix = PyMem_Malloc(prefix_len);
    if (new_prefix == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    new_prefix[0] = '\0';
    if (prefix)
        strcpy(new_prefix, prefix);
    if (ndim > 0) {
        /* Add the prefix "(shape[0],shape[1],...,shape[ndim-1])" */
        strcat(new_prefix, "(");
        for (k = 0; k < ndim; ++k) {
            if (k < ndim-1) {
                sprintf(buf, "%zd,", shape[k]);
            } else {
                sprintf(buf, "%zd)", shape[k]);
            }
            strcat(new_prefix, buf);
        }
    }
    result = _ctypes_alloc_format_string(new_prefix, suffix);
    PyMem_Free(new_prefix);
    return result;
}

/* StructParamObject and StructParam_Type are used in _ctypes_callproc()
   for argument.keep to call PyMem_Free(ptr) on Py_DECREF(argument).

   StructUnionType_paramfunc() creates such object when a ctypes Structure is
   passed by copy to a C function. */
typedef struct {
    PyObject_HEAD
    void *ptr;
    PyObject *keep;  // If set, a reference to the original CDataObject.
} StructParamObject;

#define _StructParamObject_CAST(op) ((StructParamObject *)(op))

static int
StructParam_traverse(PyObject *myself, visitproc visit, void *arg)
{
    StructParamObject *self = _StructParamObject_CAST(myself);
    Py_VISIT(Py_TYPE(self));
    Py_VISIT(self->keep);
    return 0;
}

static int
StructParam_clear(PyObject *myself)
{
    StructParamObject *self = _StructParamObject_CAST(myself);
    Py_CLEAR(self->keep);
    return 0;
}

static void
StructParam_dealloc(PyObject *myself)
{
    StructParamObject *self = _StructParamObject_CAST(myself);
    PyTypeObject *tp = Py_TYPE(self);
    PyObject_GC_UnTrack(myself);
    (void)StructParam_clear(myself);
    PyMem_Free(self->ptr);
    tp->tp_free(myself);
    Py_DECREF(tp);
}

static PyType_Slot structparam_slots[] = {
    {Py_tp_traverse, StructParam_traverse},
    {Py_tp_clear, StructParam_clear},
    {Py_tp_dealloc, StructParam_dealloc},
    {0, NULL},
};

static PyType_Spec structparam_spec = {
    .name = "_ctypes.StructParam_Type",
    .basicsize = sizeof(StructParamObject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE |
              Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_DISALLOW_INSTANTIATION),
    .slots = structparam_slots,
};

/*
  CType_Type - a base metaclass. Its instances (classes) have a StgInfo.
  */

/*[clinic input]
class _ctypes.CType_Type "PyObject *" "clinic_state()->CType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=8389fc5b74a84f2a]*/

static int
CType_Type_traverse(PyObject *self, visitproc visit, void *arg)
{
    StgInfo *info = _PyStgInfo_FromType_DuringGC(self);
    if (info) {
        Py_VISIT(info->proto);
        Py_VISIT(info->argtypes);
        Py_VISIT(info->converters);
        Py_VISIT(info->restype);
        Py_VISIT(info->checker);
        Py_VISIT(info->pointer_type);
        Py_VISIT(info->module);
    }
    Py_VISIT(Py_TYPE(self));
    return PyType_Type.tp_traverse(self, visit, arg);
}

void
ctype_clear_stginfo(StgInfo *info)
{
    assert(info);
    Py_CLEAR(info->proto);
    Py_CLEAR(info->argtypes);
    Py_CLEAR(info->converters);
    Py_CLEAR(info->restype);
    Py_CLEAR(info->checker);
    Py_CLEAR(info->pointer_type);
    Py_CLEAR(info->module);  // decref the module last
}

void
ctype_free_stginfo_members(StgInfo *info)
{
    assert(info);

    PyMem_Free(info->ffi_type_pointer.elements);
    info->ffi_type_pointer.elements = NULL;
    PyMem_Free(info->format);
    info->format = NULL;
    PyMem_Free(info->shape);
    info->shape = NULL;
    ctype_clear_stginfo(info);
}

static int
CType_Type_clear(PyObject *self)
{
    StgInfo *info = _PyStgInfo_FromType_DuringGC(self);
    if (info) {
        ctype_clear_stginfo(info);
    }
    return PyType_Type.tp_clear(self);
}

static void
CType_Type_dealloc(PyObject *self)
{
    StgInfo *info = _PyStgInfo_FromType_DuringGC(self);
    if (info) {
        ctype_free_stginfo_members(info);
    }

    PyTypeObject *tp = Py_TYPE(self);
    PyType_Type.tp_dealloc(self);
    Py_DECREF(tp);
}

/*[clinic input]
_ctypes.CType_Type.__sizeof__

    cls: defining_class
    /
Return memory consumption of the type object.
[clinic start generated code]*/

static PyValue
_ctypes_CType_Type___sizeof___impl(PyObject *self, PyTypeObject *cls)
/*[clinic end generated code: output=8c5dfcb91e72d7c3 input=d064433b6110d1ce]*/
{
    Py_ssize_t size = Py_TYPE(self)->tp_basicsize;
    size += Py_TYPE(self)->tp_itemsize * Py_SIZE(self);

    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *info;
    if (PyStgInfo_FromType(st, self, &info) < 0) {
        return PyValue_NULL;
    }
    if (info) {
        if (info->format) {
            size += strlen(info->format) + 1;
        }
        if (info->ffi_type_pointer.elements) {
            size += (info->length + 1) * sizeof(ffi_type *);
        }
        size += info->ndim * sizeof(Py_ssize_t);
    }

    return PyValue_FromInt64(size);
}

/*[clinic input]
@getter
_ctypes.CType_Type.__pointer_type__

[clinic start generated code]*/

static PyObject *
_ctypes_CType_Type___pointer_type___get_impl(PyObject *self)
/*[clinic end generated code: output=718c9ff10b2b0012 input=ad12dc835943ceb8]*/
{
    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *info;
    if (PyStgInfo_FromType(st, self, &info) < 0) {
        return NULL;
    }
    if (!info) {
        PyErr_Format(PyExc_TypeError, "%R must have storage info", self);
        return NULL;
    }
    PyObject *pointer_type;
    STGINFO_LOCK(info);
    pointer_type = Py_XNewRef(info->pointer_type);
    STGINFO_UNLOCK();
    if (pointer_type) {
        return pointer_type;
    }

    PyErr_Format(PyExc_AttributeError,
                 "%R has no attribute '__pointer_type__'",
                 self);
    return NULL;
}

/*[clinic input]
@setter
@deleter
_ctypes.CType_Type.__pointer_type__
[clinic start generated code]*/

static int
_ctypes_CType_Type___pointer_type___set_impl(PyObject *self, PyObject *value)
/*[clinic end generated code: output=6259be8ea21693fa input=07e8b7a8fcc1efc1]*/
{
    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *info;
    if (PyStgInfo_FromType(st, self, &info) < 0) {
        return -1;
    }
    if (!info) {
        PyErr_Format(PyExc_TypeError, "%R must have storage info", self);
        return -1;
    }
    STGINFO_LOCK(info);
    Py_XSETREF(info->pointer_type, Py_XNewRef(value));
    STGINFO_UNLOCK();
    return 0;
}

static PyObject *
CType_Type_repeat(PyObject *self, Py_ssize_t length);


static PyMethodDef ctype_methods[] = {
    _CTYPES_CTYPE_TYPE___SIZEOF___METHODDEF
    {0},
};

static PyGetSetDef ctype_getsets[] = {
    _CTYPES_CTYPE_TYPE___POINTER_TYPE___GETSETDEF
    { NULL, NULL }
};

static PyType_Slot ctype_type_slots[] = {
    {Py_tp_token, Py_TP_USE_SPEC},
    {Py_tp_traverse, CType_Type_traverse},
    {Py_tp_clear, CType_Type_clear},
    {Py_tp_dealloc, CType_Type_dealloc},
    {Py_tp_methods, ctype_methods},
    {Py_tp_getset, ctype_getsets},
    // Sequence protocol.
    {Py_sq_repeat, CType_Type_repeat},
    {0, NULL},
};

PyType_Spec pyctype_type_spec = {
    .name = "_ctypes.CType_Type",
    .basicsize = -(Py_ssize_t)sizeof(StgInfo),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_IMMUTABLETYPE |
              Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_BASETYPE ),
    .slots = ctype_type_slots,
};

/*
  PyCStructType_Type - a meta type/class.  Creating a new class using this one as
  __metaclass__ will call the constructor StructUnionType_new.
  It initializes the C accessible fields somehow.
*/

static PyCArgObject *
StructUnionType_paramfunc(ctypes_state *st, CDataObject *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    PyCArgObject *parg;
    PyObject *obj;
    void *ptr;

    if ((size_t)self->b_size > sizeof(void*)) {
        ptr = PyMem_Malloc(self->b_size);
        if (ptr == NULL) {
            PyErr_NoMemory();
            return NULL;
        }
        memcpy(ptr, self->b_ptr, self->b_size);

        /* Create a Python object which calls PyMem_Free(ptr) in
           its deallocator. The object will be destroyed
           at _ctypes_callproc() cleanup. */
        PyTypeObject *tp = st->StructParam_Type;
        obj = tp->tp_alloc(tp, 0);
        if (obj == NULL) {
            PyMem_Free(ptr);
            return NULL;
        }

        StructParamObject *struct_param = (StructParamObject *)obj;
        struct_param->ptr = ptr;
        struct_param->keep = Py_NewRef(self);
    } else {
        ptr = self->b_ptr;
        obj = Py_NewRef(self);
    }

    parg = PyCArgObject_new(st);
    if (parg == NULL) {
        Py_DECREF(obj);
        return NULL;
    }

    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, (PyObject *)self, &stginfo) < 0) {
        Py_DECREF(obj);
        return NULL;
    }
    assert(stginfo); /* Cannot be NULL for structure/union instances */

    parg->tag = "V";
    parg->pffi_type = &stginfo->ffi_type_pointer;
    parg->value.p = ptr;
    parg->size = self->b_size;
    parg->obj = obj;
    return parg;
}


static int
StructUnionType_init(PyObject *self, PyObject *args, PyObject *kwds, int isStruct)
{
    PyObject *fields;

    PyObject *attrdict = PyType_GetDict((PyTypeObject *)self);
    if (!attrdict) {
        return -1;
    }

    /* keep this for bw compatibility */
    int r = PyDict_ContainsValue(attrdict, _PyValue_FromObjectKnown(&_Py_ID(_abstract_)));
    if (r > 0) {
        Py_DECREF(attrdict);
        return 0;
    }
    if (r < 0) {
        Py_DECREF(attrdict);
        return -1;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *info = PyStgInfo_Init(st, (PyTypeObject *)self);
    if (!info) {
        Py_DECREF(attrdict);
        return -1;
    }

    info->format = _ctypes_alloc_format_string(NULL, "B");
    if (info->format == NULL) {
        Py_DECREF(attrdict);
        return -1;
    }

    info->paramfunc = StructUnionType_paramfunc;

    PyValue fields_v;
    int rc_dict = PyDict_GetValue(attrdict, PyValue_FromObjectBorrow(&_Py_ID(_fields_)), &fields_v);
    fields = NULL;
    if (rc_dict > 0 && (fields = _PyValue_AsObjectStealAt(fields_v, BOX_SITE_DICT)) == NULL) {
        rc_dict = -1;
    }
    if (rc_dict < 0) {
        Py_DECREF(attrdict);
        return -1;
    }
    Py_CLEAR(attrdict);
    if (fields) {
        if (_PyValue_SetAttr(PyValue_FromObjectBorrow(self), &_Py_ID(_fields_), PyValue_FromObjectBorrow(fields)) < 0) {
            Py_DECREF(fields);
            return -1;
        }
        Py_DECREF(fields);
        return 0;
    }
    else {
        StgInfo *baseinfo;
        if (PyStgInfo_FromType(st, (PyObject *)((PyTypeObject *)self)->tp_base,
                               &baseinfo) < 0) {
            return -1;
        }
        if (baseinfo == NULL) {
            return 0;
        }
        int ret = 0;
        STGINFO_LOCK(baseinfo);
        /* copy base info */
        ret = PyCStgInfo_clone(info, baseinfo);
        if (ret >= 0) {
            stginfo_set_dict_final_lock_held(baseinfo); /* set the 'final' flag in the baseclass info */
        }
        STGINFO_UNLOCK();
        return ret;
    }
    return 0;
}

static int
PyCStructType_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    return StructUnionType_init(self, args, kwds, 1);
}

static int
UnionType_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    return StructUnionType_init(self, args, kwds, 0);
}

/*[clinic input]
class _ctypes.CDataType "PyObject *" "clinic_state()->CType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=466a505a93d73156]*/


/*[clinic input]
_ctypes.CDataType.from_address as CDataType_from_address

    type: self
    cls: defining_class
    value: object
    /

C.from_address(integer) -> C instance

Access a C instance at the specified address.
[clinic start generated code]*/

static PyValue
CDataType_from_address_impl(PyObject *type, PyTypeObject *cls,
                            PyValueBorrow value)
/*[clinic end generated code: output=e52524d7493085c3 input=827a22cefe380c01]*/
{
    void *buf;
    if (!PyType_IsSubtype(PyValue_TYPE(value), &PyLong_Type)) {
        PyErr_SetString(PyExc_TypeError,
                        "integer expected");
        return PyValue_NULL;
    }
    buf = (void *)_PyValue_IntAsVoidPtr(value);
    if (PyErr_Occurred())
        return PyValue_NULL;
    ctypes_state *st = get_module_state_by_class(cls);
    return _PyValue_FromObjectResult(PyCData_AtAddress(st, type, buf));
}

static int
KeepRef(CDataObject *target, Py_ssize_t index, PyObject *keep);

static void
keepref_frame_mark_direct_write(ctypes_state *st, CDataObject *obj,
                                const char *ptr, Py_ssize_t write_size);

static PyObject *
cdata_find_buffer_owner(ctypes_state *st, PyObject *b_objects,
                        const char *ptr, Py_ssize_t write_size,
                        uint64_t max_gen,
                        uintptr_t expected_owner_addr,
                        uint64_t expected_owner_gen,
                        const void *expected_mv_mbuf,
                        const void *expected_mv_obj);
static int ctypes_inline_box_cache_has_entries(CDataInlineBoxCache *cache);
static int ctypes_inline_box_cache_track_mv(CDataInlineBoxCache *cache,
                                            PyObject *mv);

/*[clinic input]
_ctypes.CDataType.from_buffer as CDataType_from_buffer

    type: self
    cls: defining_class
    obj: object
    offset: Py_ssize_t(allow_negative=False) = 0
    /

C.from_buffer(object, offset=0) -> C instance

Create a C instance from a writeable buffer.
[clinic start generated code]*/

static PyValue
CDataType_from_buffer_impl(PyObject *type, PyTypeObject *cls,
                           PyValueBorrow obj, Py_ssize_t offset)
/*[clinic end generated code: output=e3876851f6e5723c input=8f43e6bc44373180]*/
{
    PyObject *mv;
    PyObject *result;
    Py_buffer *buffer;

    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *info;
    if (PyStgInfo_FromType(st, type, &info) < 0) {
        return PyValue_NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError, "abstract class");
        return PyValue_NULL;
    }

    PyObject *bufobj = _PyValue_AsObjectAt(obj, BOX_SITE_PARSER);
    if (bufobj == NULL) {
        return PyValue_NULL;
    }
    mv = PyMemoryView_FromObject(bufobj);
    Py_DECREF(bufobj);
    if (mv == NULL)
        return PyValue_NULL;

    buffer = PyMemoryView_GET_BUFFER(mv);

    if (buffer->readonly) {
        PyErr_SetString(PyExc_TypeError,
            "underlying buffer is not writable");
        Py_DECREF(mv);
        return PyValue_NULL;
    }

    if (!PyBuffer_IsContiguous(buffer, 'C')) {
        PyErr_SetString(PyExc_TypeError,
            "underlying buffer is not C contiguous");
        Py_DECREF(mv);
        return PyValue_NULL;
    }

    if (info->size > buffer->len - offset) {
        PyErr_Format(PyExc_ValueError,
                     "Buffer size too small "
                     "(%zd instead of at least %zd bytes)",
                     buffer->len, info->size + offset);
        Py_DECREF(mv);
        return PyValue_NULL;
    }

    if (PySys_Audit("ctypes.cdata/buffer", "nnn",
                    (Py_ssize_t)buffer->buf, buffer->len, offset) < 0) {
        Py_DECREF(mv);
        return PyValue_NULL;
    }

    result = PyCData_AtAddress(st, type, (char *)buffer->buf + offset);
    if (result == NULL) {
        Py_DECREF(mv);
        return PyValue_NULL;
    }

    int track_mv = ((info->flags & (TYPEFLAG_ISPOINTER | TYPEFLAG_HASPOINTER)) != 0 &&
                    ctypes_inline_box_cache_has_entries(st->inline_box_cache));
    if (track_mv) {
        Py_INCREF(mv);
    }

    if (-1 == KeepRef((CDataObject *)result, -1, mv)) {
        if (track_mv) {
            Py_DECREF(mv);
        }
        Py_DECREF(result);
        return PyValue_NULL;
    }

    if (track_mv) {
        int tr = ctypes_inline_box_cache_track_mv(st->inline_box_cache, mv);
        Py_DECREF(mv);
        if (tr < 0) {
            Py_DECREF(result);
            return PyValue_NULL;
        }
    }

    return _PyValue_FromObjectResult(result);
}

static inline PyObject *
generic_pycdata_new(ctypes_state *st,
                    PyTypeObject *type, PyObject *args, PyObject *kwds);

static PyObject *
GenericPyCData_new(PyTypeObject *type, PyObject *args, PyObject *kwds);

/*[clinic input]
_ctypes.CDataType.from_buffer_copy as CDataType_from_buffer_copy

    type: self
    cls: defining_class
    buffer: Py_buffer
    offset: Py_ssize_t(allow_negative=False) = 0
    /

C.from_buffer_copy(object, offset=0) -> C instance

Create a C instance from a readable buffer.
[clinic start generated code]*/

static PyValue
CDataType_from_buffer_copy_impl(PyObject *type, PyTypeObject *cls,
                                Py_buffer *buffer, Py_ssize_t offset)
/*[clinic end generated code: output=9a07293b3857a12d input=41f97f512295ceec]*/
{
    PyObject *result;

    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *info;
    if (PyStgInfo_FromType(st, type, &info) < 0) {
        return PyValue_NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError, "abstract class");
        return PyValue_NULL;
    }

    if (info->size > buffer->len - offset) {
        PyErr_Format(PyExc_ValueError,
                     "Buffer size too small (%zd instead of at least %zd bytes)",
                     buffer->len, info->size + offset);
        return PyValue_NULL;
    }

    if (PySys_Audit("ctypes.cdata/buffer", "nnn",
                    (Py_ssize_t)buffer->buf, buffer->len, offset) < 0) {
        return PyValue_NULL;
    }

    result = generic_pycdata_new(st, (PyTypeObject *)type, NULL, NULL);
    if (result != NULL) {
        assert(_PyObject_IsUniquelyReferenced(result));
        memcpy(((CDataObject *) result)->b_ptr, (char *)buffer->buf + offset, info->size);
    }
    return _PyValue_FromObjectResult(result);
}

/*[clinic input]
_ctypes.CDataType.in_dll as CDataType_in_dll

    type: self
    cls: defining_class
    dll: object
    name: str
    /

C.in_dll(dll, name) -> C instance

Access a C instance in a dll.
[clinic start generated code]*/

static PyValue
CDataType_in_dll_impl(PyObject *type, PyTypeObject *cls, PyValueBorrow dll,
                      const char *name)
/*[clinic end generated code: output=cc1fb7e65bbbb2a2 input=f85bf281477042b4]*/
{
    PyObject *obj;
    void *handle;
    void *address;

    PyObject *dllobj = _PyValue_AsObjectAt(dll, BOX_SITE_PARSER);
    if (dllobj == NULL) {
        return PyValue_NULL;
    }
    if (PySys_Audit("ctypes.dlsym", "Os", dllobj, name) < 0) {
        Py_DECREF(dllobj);
        return PyValue_NULL;
    }

    obj = PyObject_GetAttrString(dllobj, "_handle");
    Py_DECREF(dllobj);
    if (!obj)
        return PyValue_NULL;
    if (!PyLong_Check(obj)) {
        PyErr_SetString(PyExc_TypeError,
                        "the _handle attribute of the second argument must be an integer");
        Py_DECREF(obj);
        return PyValue_NULL;
    }
    handle = (void *)_PyValue_IntAsVoidPtr(PyValue_FromObjectBorrow(obj));
    Py_DECREF(obj);
    if (PyErr_Occurred()) {
        PyErr_SetString(PyExc_ValueError,
                        "could not convert the _handle attribute to a pointer");
        return PyValue_NULL;
    }

#undef USE_DLERROR
#ifdef MS_WIN32
    Py_BEGIN_ALLOW_THREADS
    address = (void *)GetProcAddress(handle, name);
    Py_END_ALLOW_THREADS
#else
    #ifdef __CYGWIN__
        // dlerror() isn't very helpful on cygwin
    #else
        #define USE_DLERROR
        /* dlerror() always returns the latest error.
         *
         * Clear the previous value before calling dlsym(),
         * to ensure we can tell if our call resulted in an error.
         */
        (void)dlerror();
    #endif
    address = (void *)dlsym(handle, name);
#endif

    if (address) {
        ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
        return _PyValue_FromObjectResult(PyCData_AtAddress(st, type, address));
    }

    #ifdef USE_DLERROR
    const char *dlerr = dlerror();
    if (dlerr) {
        _PyErr_SetLocaleString(PyExc_ValueError, dlerr);
        return PyValue_NULL;
    }
    #endif
#undef USE_DLERROR
    PyErr_Format(PyExc_ValueError, "symbol '%s' not found", name);
    return PyValue_NULL;
}

/* The parameter conversion works on objects; CDataType_from_param_impl boxes an
   inline int or float once and calls this. */
static PyObject *
CDataType_from_param_object(PyObject *type, PyTypeObject *cls, PyObject *value)
{
    PyObject *as_parameter;
    int res = PyObject_IsInstance(value, type);
    if (res == -1)
        return NULL;
    if (res) {
        return Py_NewRef(value);
    }
    ctypes_state *st = get_module_state_by_class(cls);
    if (PyCArg_CheckExact(st, value)) {
        PyCArgObject *p = (PyCArgObject *)value;
        PyObject *ob = p->obj;
        const char *ob_name;
        StgInfo *info;
        if (PyStgInfo_FromType(st, type, &info) < 0) {
            return NULL;
        }
        /* If we got a PyCArgObject, we must check if the object packed in it
           is an instance of the type's info->proto */
        if(info && ob) {
            res = PyObject_IsInstance(ob, info->proto);
            if (res == -1)
                return NULL;
            if (res) {
                return Py_NewRef(value);
            }
        }
        ob_name = (ob) ? Py_TYPE(ob)->tp_name : "???";
        PyErr_Format(PyExc_TypeError,
                     "expected %s instance instead of pointer to %s",
                     ((PyTypeObject *)type)->tp_name, ob_name);
        return NULL;
    }

    if (PyObject_GetOptionalAttr(value, &_Py_ID(_as_parameter_), &as_parameter) < 0) {
        return NULL;
    }
    if (as_parameter) {
        if (_Py_EnterRecursiveCall(" while processing _as_parameter_")) {
            Py_DECREF(as_parameter);
            return NULL;
        }
        value = CDataType_from_param_object(type, cls, as_parameter);
        Py_DECREF(as_parameter);
        _Py_LeaveRecursiveCall();
        return value;
    }
    PyErr_Format(PyExc_TypeError,
                 "expected %s instance instead of %s",
                 ((PyTypeObject *)type)->tp_name,
                 Py_TYPE(value)->tp_name);
    return NULL;
}

/*[clinic input]
_ctypes.CDataType.from_param as CDataType_from_param

    type: self
    cls: defining_class
    value: object
    /

Convert a Python object into a function call parameter.
[clinic start generated code]*/

static PyValue
CDataType_from_param_impl(PyObject *type, PyTypeObject *cls,
                          PyValueBorrow value)
/*[clinic end generated code: output=582f814c1eb90406 input=275a52c4899ddff0]*/
{
    PyObject *obj = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = CDataType_from_param_object(type, cls, obj);
    Py_DECREF(obj);
    return _PyValue_FromObjectResult(res);
}

static PyMethodDef CDataType_methods[] = {
    CDATATYPE_FROM_PARAM_METHODDEF
    CDATATYPE_FROM_ADDRESS_METHODDEF
    CDATATYPE_FROM_BUFFER_METHODDEF
    CDATATYPE_FROM_BUFFER_COPY_METHODDEF
    CDATATYPE_IN_DLL_METHODDEF
    { NULL, NULL },
};

static PyObject *
CType_Type_repeat(PyObject *self, Py_ssize_t length)
{
    if (length < 0)
        return PyErr_Format(PyExc_ValueError,
                            "Array length must be >= 0, not %zd",
                            length);
    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    return PyCArrayType_from_ctype(st, self, length);
}

static int
_structunion_setattro(PyObject *self, PyObject *key, PyObject *value, int is_struct)
{
    /* XXX Should we disallow deleting _fields_? */
    if (PyUnicode_Check(key)
            && _PyUnicode_EqualToASCIIString(key, "_fields_"))
    {
        if (PyCStructUnionType_update_stginfo(self, value, is_struct) < 0) {
            return -1;
        }
    }

    return _PyValue_CallSetAttrBase(
        &PyType_Type, PyType_Type.tp_setattro,
        PyValue_FromObjectBorrow(self), key,
        PyValue_FromObjectBorrow(value));
}

static int
PyCStructType_setattro(PyObject *self, PyObject *key, PyObject *value)
{
    return _structunion_setattro(self, key, value, 1);
}

static int
UnionType_setattro(PyObject *self, PyObject *key, PyObject *value)
{
    return _structunion_setattro(self, key, value, 0);
}

static PyType_Slot pycstruct_type_slots[] = {
    {Py_tp_setattro, PyCStructType_setattro},
    {Py_tp_doc, PyDoc_STR("metatype for the CData Objects")},
    {Py_tp_methods, CDataType_methods},
    {Py_tp_init, PyCStructType_init},
    {0, NULL},
};

static PyType_Spec pycstruct_type_spec = {
    .name = "_ctypes.PyCStructType",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycstruct_type_slots,
};

static PyType_Slot union_type_slots[] = {
    {Py_tp_setattro, UnionType_setattro},
    {Py_tp_doc, PyDoc_STR("metatype for the Union Objects")},
    {Py_tp_methods, CDataType_methods},
    {Py_tp_init, UnionType_init},
    {0, NULL},
};

static PyType_Spec union_type_spec = {
    .name = "_ctypes.UnionType",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = union_type_slots,
};

/******************************************************************/

/*

The PyCPointerType_Type metaclass must ensure that the subclass of Pointer can be
created. It must check for a _type_ attribute in the class. Since are no
runtime created properties, a CField is probably *not* needed ?

class IntPointer(Pointer):
    _type_ = "i"

The PyCPointer_Type provides the functionality: a contents method/property, a
size property/method, and the sequence protocol.

*/

/*[clinic input]
class _ctypes.PyCPointerType "PyObject *" "clinic_state()->PyCPointerType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=c45e96c1f7645ab7]*/


static int
PyCPointerType_SetProto(ctypes_state *st, PyObject *self, StgInfo *stginfo, PyObject *proto)
{
    if (!proto || !PyType_Check(proto)) {
        PyErr_SetString(PyExc_TypeError,
                        "_type_ must be a type");
        return -1;
    }
    StgInfo *info;
    if (PyStgInfo_FromType(st, proto, &info) < 0) {
        return -1;
    }
    if (!info) {
        PyErr_Format(PyExc_TypeError, "%R must have storage info", proto);
        return -1;
    }
    Py_XSETREF(stginfo->proto, Py_NewRef(proto));

    // Set the format string for the pointer type based on element type.
    // If info->format is NULL, this is a pointer to an incomplete type.
    // We create a generic format string 'pointer to bytes' in this case.
    char *new_format = NULL;
    STGINFO_LOCK(info);
    if (info->pointer_type == NULL) {
        Py_XSETREF(info->pointer_type, Py_NewRef(self));
    }
    const char *current_format = info->format ? info->format : "B";
    if (info->shape != NULL) {
        // pointer to an array: the shape needs to be prefixed
        new_format = _ctypes_alloc_format_string_with_shape(
            info->ndim, info->shape, "&", current_format);
    } else {
        new_format = _ctypes_alloc_format_string("&", current_format);
    }
    PyMem_Free(stginfo->format);
    stginfo->format = new_format;
    STGINFO_UNLOCK();

    if (new_format == NULL) {
        return -1;
    }
    return 0;
}

static PyCArgObject *
PyCPointerType_paramfunc(ctypes_state *st, CDataObject *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    PyCArgObject *parg;

    parg = PyCArgObject_new(st);
    if (parg == NULL)
        return NULL;

    parg->tag = "P";
    parg->pffi_type = &ffi_type_pointer;
    parg->obj = Py_NewRef(self);
    parg->value.p = *(void **)self->b_ptr;
    return parg;
}

static int
PyCPointerType_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *proto;
    PyObject *typedict;

    PyValue typedict_v = PyTuple_GetValue(args, 2);
    typedict = PyValue_IsNull(typedict_v) ? NULL : _PyValue_AsObjectStealAt(typedict_v, BOX_SITE_TUPLE);
    if (!typedict) {
        return -1;
    }

/*
  stginfo items size, align, length contain info about pointers itself,
  stginfo->proto has info about the pointed to type!
*/
    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *stginfo = PyStgInfo_Init(st, (PyTypeObject *)self);
    if (!stginfo) {
        Py_DECREF(typedict);
        return -1;
    }
    stginfo->size = sizeof(void *);
    stginfo->align = _ctypes_get_fielddesc("P")->pffi_type->alignment;
    stginfo->length = 1;
    stginfo->ffi_type_pointer = ffi_type_pointer;
    stginfo->paramfunc = PyCPointerType_paramfunc;
    stginfo->flags |= TYPEFLAG_ISPOINTER;

    PyValue proto_v;
    int rc = PyDict_GetValue(typedict, PyValue_FromObjectBorrow(&_Py_ID(_type_)), &proto_v);
    proto = NULL;
    if (rc > 0 && (proto = _PyValue_AsObjectStealAt(proto_v, BOX_SITE_DICT)) == NULL) {
        rc = -1;
    }
    Py_DECREF(typedict);
    if (rc < 0) {
        return -1;
    }
    if (proto) {
        if (PyCPointerType_SetProto(st, self, stginfo, proto) < 0) {
            Py_DECREF(proto);
            return -1;
        }
        Py_DECREF(proto);
    }

    return 0;
}

/*[clinic input]
_ctypes.PyCPointerType.set_type as PyCPointerType_set_type

    self: self(type="PyTypeObject *")
    cls: defining_class
    type: object
    /
[clinic start generated code]*/

static PyValue
PyCPointerType_set_type_impl(PyTypeObject *self, PyTypeObject *cls,
                             PyValueBorrow type)
/*[clinic end generated code: output=6a301ffc8cd6b2c9 input=67e1e8df921f123e]*/
{
    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)self, &info) < 0) {
        return PyValue_NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return PyValue_NULL;
    }

    PyObject *typeobj = _PyValue_AsObjectAt(type, BOX_SITE_PARSER);
    if (typeobj == NULL) {
        return PyValue_NULL;
    }
    if (PyCPointerType_SetProto(st, (PyObject *)self, info, typeobj) < 0) {
        Py_DECREF(typeobj);
        return PyValue_NULL;
    }
    if (_PyValue_SetAttr(_PyValue_FromObjectKnown((PyObject *)self), &_Py_ID(_type_), PyValue_FromObjectBorrow(typeobj)) < 0) {
        Py_DECREF(typeobj);
        return PyValue_NULL;
    }
    Py_DECREF(typeobj);
    return PyValue_None;
}

static PyObject *_byref(ctypes_state *, PyObject *);

/* The parameter conversion works on objects; PyCPointerType_from_param_impl boxes an
   inline int or float once and calls this. */
static PyObject *
PyCPointerType_from_param_object(PyObject *type, PyTypeObject *cls, PyObject *value)
{
    if (value == Py_None) {
        /* ConvParam will convert to a NULL pointer later */
        return Py_NewRef(value);
    }

    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *typeinfo;
    if (PyStgInfo_FromType(st, type, &typeinfo) < 0) {
        return NULL;
    }
    if (!typeinfo) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return NULL;
    }

    /* If we expect POINTER(<type>), but receive a <type> instance, accept
       it by calling byref(<type>).
    */
    if (typeinfo->proto == NULL) {
        PyErr_SetString(
            PyExc_TypeError,
            "cannot convert argument: POINTER _type_ type is not set"
        );
        return NULL;
    }
    switch (PyObject_IsInstance(value, typeinfo->proto)) {
    case 1:
        Py_INCREF(value); /* _byref steals a refcount */
        return _byref(st, value);
    case -1:
        return NULL;
    default:
        break;
    }

    if (PointerObject_Check(st, value) || ArrayObject_Check(st, value)) {
        /* Array instances are also pointers when
           the item types are the same.
        */
        StgInfo *v;
        if (PyStgInfo_FromObject(st, value, &v) < 0) {
            return NULL;
        }
        assert(v); /* Cannot be NULL for pointer or array objects */
        int ret = PyObject_IsSubclass(v->proto, typeinfo->proto);
        if (ret < 0) {
            return NULL;
        }
        if (ret) {
            return Py_NewRef(value);
        }
    }

    PyObject *as_parameter;
    if (PyObject_GetOptionalAttr(value, &_Py_ID(_as_parameter_), &as_parameter) < 0) {
        return NULL;
    }
    if (as_parameter) {
        if (_Py_EnterRecursiveCall(" while processing _as_parameter_")) {
            Py_DECREF(as_parameter);
            return NULL;
        }
        value = PyCPointerType_from_param_object(type, cls, as_parameter);
        Py_DECREF(as_parameter);
        _Py_LeaveRecursiveCall();
        return value;
    }
    return CDataType_from_param_object(type, cls, value);
}

/*[clinic input]
_ctypes.PyCPointerType.from_param as PyCPointerType_from_param

    type: self
    cls: defining_class
    value: object
    /

Convert a Python object into a function call parameter.
[clinic start generated code]*/

static PyValue
PyCPointerType_from_param_impl(PyObject *type, PyTypeObject *cls,
                               PyValueBorrow value)
/*[clinic end generated code: output=4fda1ac6b1c5361a input=6c231276e3997884]*/
{
    PyObject *obj = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = PyCPointerType_from_param_object(type, cls, obj);
    Py_DECREF(obj);
    return _PyValue_FromObjectResult(res);
}

static PyMethodDef PyCPointerType_methods[] = {
    CDATATYPE_FROM_ADDRESS_METHODDEF
    CDATATYPE_FROM_BUFFER_METHODDEF
    CDATATYPE_FROM_BUFFER_COPY_METHODDEF
    CDATATYPE_IN_DLL_METHODDEF
    PYCPOINTERTYPE_FROM_PARAM_METHODDEF
    PYCPOINTERTYPE_SET_TYPE_METHODDEF
    { NULL, NULL },
};

static PyType_Slot pycpointer_type_slots[] = {
    {Py_tp_doc, PyDoc_STR("metatype for the Pointer Objects")},
    {Py_tp_methods, PyCPointerType_methods},
    {Py_tp_init, PyCPointerType_init},
    {0, NULL},
};

static PyType_Spec pycpointer_type_spec = {
    .name = "_ctypes.PyCPointerType",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycpointer_type_slots,
};


/******************************************************************/
/*
  PyCArrayType_Type
*/
/*
  PyCArrayType_init ensures that the new Array subclass created has a _length_
  attribute, and a _type_ attribute.
*/
/*[clinic input]
class _ctypes.PyCArrayType_Type "CDataObject *" "clinic_state()->PyCArrayType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=6340cbaead1bf3f3]*/

/*[clinic input]
@critical_section
@setter
_ctypes.PyCArrayType_Type.raw
    value: Py_buffer
[clinic start generated code]*/

static int
_ctypes_PyCArrayType_Type_raw_set_impl(CDataObject *self, Py_buffer *value)
/*[clinic end generated code: output=273e537dc31f4bbd input=90775c9408b1bb59]*/
{
    if (value->len > self->b_size) {
        PyErr_SetString(PyExc_ValueError,
                        "byte string too long");
        return -1;
    }
    memcpy(self->b_ptr, value->buf, value->len);
    if (value->len > 0) {
        ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
        keepref_frame_mark_direct_write(st, self, self->b_ptr, value->len);
    }
    return 0;
}

/*[clinic input]
@critical_section
@getter
_ctypes.PyCArrayType_Type.raw
[clinic start generated code]*/

static PyObject *
_ctypes_PyCArrayType_Type_raw_get_impl(CDataObject *self)
/*[clinic end generated code: output=3a90be6f43764e31 input=4c49bbb715235ba7]*/
{
    return PyBytes_FromStringAndSize(self->b_ptr, self->b_size);
}

/*[clinic input]
@critical_section
@getter
_ctypes.PyCArrayType_Type.value
[clinic start generated code]*/

static PyObject *
_ctypes_PyCArrayType_Type_value_get_impl(CDataObject *self)
/*[clinic end generated code: output=fb0636f4d8875483 input=2432a2aeb1ed78d1]*/
{
    Py_ssize_t i;
    PyObject *res;
    char *ptr = self->b_ptr;
    for (i = 0; i < self->b_size; ++i)
        if (*ptr++ == '\0')
            break;
    res = PyBytes_FromStringAndSize(self->b_ptr, i);
    return res;
}

/*[clinic input]
@critical_section
@setter
_ctypes.PyCArrayType_Type.value
    value: object(subclass_of='&PyBytes_Type', type='PyBytesObject *')
[clinic start generated code]*/

static int
_ctypes_PyCArrayType_Type_value_set_impl(CDataObject *self,
                                         PyBytesObject *value)
/*[clinic end generated code: output=21cbd436230dc33e input=47d40501c4ecae23]*/
{
    Py_ssize_t size = PyBytes_GET_SIZE(value);
    if (size > self->b_size) {
        PyErr_SetString(PyExc_ValueError,
                        "byte string too long");
        return -1;
    }

    memcpy(self->b_ptr, PyBytes_AS_STRING(value), size);
    Py_ssize_t written = size;
    if (size < self->b_size) {
        self->b_ptr[size] = '\0';
        written = size + 1;
    }
    if (written > 0) {
        ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
        keepref_frame_mark_direct_write(st, self, self->b_ptr, written);
    }
    return 0;
}

static PyGetSetDef CharArray_getsets[] = {
    _CTYPES_PYCARRAYTYPE_TYPE_RAW_GETSETDEF
    _CTYPES_PYCARRAYTYPE_TYPE_VALUE_GETSETDEF
    { NULL, NULL }
};

static PyObject *
WCharArray_get_value_lock_held(PyObject *op)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(op);
    Py_ssize_t i;
    PyObject *res;
    CDataObject *self = _CDataObject_CAST(op);
    wchar_t *ptr = (wchar_t *)self->b_ptr;
    for (i = 0; i < self->b_size/(Py_ssize_t)sizeof(wchar_t); ++i)
        if (*ptr++ == (wchar_t)0)
            break;
    res = PyUnicode_FromWideChar((wchar_t *)self->b_ptr, i);
    return res;
}

static PyObject *
WCharArray_get_value(PyObject *op, void *Py_UNUSED(ignored))
{
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(op);
    res = WCharArray_get_value_lock_held(op);
    Py_END_CRITICAL_SECTION();
    return res;
}

static int
WCharArray_set_value_lock_held(PyObject *op, PyObject *value)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(op);
    CDataObject *self = _CDataObject_CAST(op);

    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError,
                        "can't delete attribute");
        return -1;
    }
    if (!PyUnicode_Check(value)) {
        PyErr_Format(PyExc_TypeError,
                        "unicode string expected instead of %s instance",
                        Py_TYPE(value)->tp_name);
        return -1;
    }

    Py_ssize_t size = self->b_size / sizeof(wchar_t);
    Py_ssize_t len = PyUnicode_AsWideChar(value, NULL, 0);
    if (len < 0) {
        return -1;
    }
    // PyUnicode_AsWideChar() returns number of wchars including trailing null byte,
    // when it is called with NULL.
    assert(len > 0);
    if (len - 1 > size) {
        PyErr_SetString(PyExc_ValueError, "string too long");
        return -1;
    }
    Py_ssize_t rc;
    rc = PyUnicode_AsWideChar(value, (wchar_t *)self->b_ptr, size);
    if (rc < 0) {
        return -1;
    }
    Py_ssize_t written_wchars = (rc < size) ? (rc + 1) : rc;
    if (written_wchars > 0) {
        ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
        keepref_frame_mark_direct_write(
            st, self, self->b_ptr,
            written_wchars * (Py_ssize_t)sizeof(wchar_t));
    }
    return 0;
}

static int
WCharArray_set_value(PyObject *op, PyObject *value, void *Py_UNUSED(ignored))
{
    int rc;
    Py_BEGIN_CRITICAL_SECTION(op);
    rc = WCharArray_set_value_lock_held(op, value);
    Py_END_CRITICAL_SECTION();
    return rc;
}

static PyGetSetDef WCharArray_getsets[] = {
    { "value", WCharArray_get_value, WCharArray_set_value, "string value" },
    { NULL, NULL }
};

/*
  The next function is copied from Python's typeobject.c.

  It is used to attach getsets to a type *after* it
  has been created: Arrays of characters have additional getsets to treat them
  as strings.
 */

static int
add_getset(PyTypeObject *type, PyGetSetDef *gsp)
{
    PyObject *dict = type->tp_dict;
    for (; gsp->name != NULL; gsp++) {
        PyObject *descr;
        descr = PyDescr_NewGetSet(type, gsp);
        if (descr == NULL)
            return -1;
        if (PyDict_SetValueString(dict, gsp->name, PyValue_FromObjectBorrow(descr)) < 0) {
            Py_DECREF(descr);
            return -1;
        }
        Py_DECREF(descr);
    }
    return 0;
}

static PyCArgObject *
PyCArrayType_paramfunc(ctypes_state *st, CDataObject *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    PyCArgObject *p = PyCArgObject_new(st);
    if (p == NULL)
        return NULL;
    p->tag = "P";
    p->pffi_type = &ffi_type_pointer;
    p->value.p = (char *)self->b_ptr;
    p->obj = Py_NewRef(self);
    return p;
}

static int
PyCArrayType_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *length_attr, *type_attr;
    Py_ssize_t length;
    Py_ssize_t itemsize, itemalign;

    /* Initialize these variables to NULL so that we can simplify error
       handling by using Py_XDECREF.  */
    type_attr = NULL;

    if (PyObject_GetOptionalAttr(self, &_Py_ID(_length_), &length_attr) < 0) {
        goto error;
    }
    if (!length_attr) {
        PyErr_SetString(PyExc_AttributeError,
                        "class must define a '_length_' attribute");
        goto error;
    }

    if (!PyLong_Check(length_attr)) {
        Py_DECREF(length_attr);
        PyErr_SetString(PyExc_TypeError,
                        "The '_length_' attribute must be an integer");
        goto error;
    }

    if (_PyLong_IsNegative((PyLongObject *)length_attr)) {
        Py_DECREF(length_attr);
        PyErr_SetString(PyExc_ValueError,
                        "The '_length_' attribute must not be negative");
        goto error;
    }

    length = _PyValue_IntAsSsize_t(PyValue_FromObjectBorrow(length_attr));
    Py_DECREF(length_attr);
    if (length == -1 && PyErr_Occurred()) {
        if (PyErr_ExceptionMatches(PyExc_OverflowError)) {
            PyErr_SetString(PyExc_OverflowError,
                            "The '_length_' attribute is too large");
        }
        goto error;
    }

    if (PyObject_GetOptionalAttr(self, &_Py_ID(_type_), &type_attr) < 0) {
        goto error;
    }
    if (!type_attr) {
        PyErr_SetString(PyExc_AttributeError,
                        "class must define a '_type_' attribute");
        goto error;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *stginfo = PyStgInfo_Init(st, (PyTypeObject*)self);
    if (!stginfo) {
        goto error;
    }

    StgInfo *iteminfo;
    if (PyStgInfo_FromType(st, type_attr, &iteminfo) < 0) {
        goto error;
    }
    if (!iteminfo) {
        PyErr_SetString(PyExc_TypeError,
                        "_type_ must have storage info");
        goto error;
    }

    assert(iteminfo->format);
    stginfo->format = _ctypes_alloc_format_string(NULL, iteminfo->format);
    if (stginfo->format == NULL)
        goto error;
    stginfo->ndim = iteminfo->ndim + 1;
    stginfo->shape = PyMem_Malloc(sizeof(Py_ssize_t) * stginfo->ndim);
    if (stginfo->shape == NULL) {
        PyErr_NoMemory();
        goto error;
    }
    stginfo->shape[0] = length;
    if (stginfo->ndim > 1) {
        memmove(&stginfo->shape[1], iteminfo->shape,
            sizeof(Py_ssize_t) * (stginfo->ndim - 1));
    }

    itemsize = iteminfo->size;
    if (itemsize != 0 && length > PY_SSIZE_T_MAX / itemsize) {
        PyErr_SetString(PyExc_OverflowError,
                        "array too large");
        goto error;
    }

    itemalign = iteminfo->align;

    if (iteminfo->flags & (TYPEFLAG_ISPOINTER | TYPEFLAG_HASPOINTER))
        stginfo->flags |= TYPEFLAG_HASPOINTER;

    stginfo->size = itemsize * length;
    stginfo->align = itemalign;
    stginfo->length = length;
    stginfo->proto = type_attr;
    type_attr = NULL;

    stginfo->paramfunc = &PyCArrayType_paramfunc;

    /* Arrays are passed as pointers to function calls. */
    stginfo->ffi_type_pointer = ffi_type_pointer;

    /* Special case for character arrays.
       A permanent annoyance: char arrays are also strings!
    */
    if (iteminfo->getfunc == _ctypes_get_fielddesc("c")->getfunc) {
        if (-1 == add_getset((PyTypeObject*)self, CharArray_getsets))
            goto error;
    }
    else if (iteminfo->getfunc == _ctypes_get_fielddesc("u")->getfunc) {
        if (-1 == add_getset((PyTypeObject*)self, WCharArray_getsets))
            goto error;
    }

    return 0;
error:
    Py_XDECREF(type_attr);
    return -1;
}

static PyType_Slot pycarray_type_slots[] = {
    {Py_tp_doc, PyDoc_STR("metatype for the Array Objects")},
    {Py_tp_methods, CDataType_methods},
    {Py_tp_init, PyCArrayType_init},
    {0, NULL},
};

static PyType_Spec pycarray_type_spec = {
    .name = "_ctypes.PyCArrayType",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycarray_type_slots,
};

/******************************************************************/
/*
  PyCSimpleType_Type
*/
/*

PyCSimpleType_init ensures that the new Simple_Type subclass created has a valid
_type_ attribute.

*/

/*[clinic input]
class _ctypes.PyCSimpleType "PyObject *" "clinic_state()->PyCSimpleType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=d5a45772668e7f49]*/

/*[clinic input]
class _ctypes.c_wchar_p "PyObject *" "clinic_state_sub()->PyCSimpleType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=468de7283d622d47]*/

/*[clinic input]
class _ctypes.c_char_p "PyObject *" "clinic_state_sub()->PyCSimpleType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=e750865616e7dcea]*/

/*[clinic input]
class _ctypes.c_void_p "PyObject *" "clinic_state_sub()->PyCSimpleType_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=dd4d9646c56f43a9]*/


/* The parameter conversion works on objects; c_wchar_p_from_param_impl boxes an
   inline int or float once and calls this. */
static PyObject *
c_wchar_p_from_param_object(PyObject *type, PyTypeObject *cls, PyObject *value)
{
    PyObject *as_parameter;
    int res;
    if (value == Py_None) {
        Py_RETURN_NONE;
    }
    ctypes_state *st = get_module_state_by_class(cls->tp_base);
    if (PyUnicode_Check(value)) {
        PyCArgObject *parg;
        struct fielddesc *fd = _ctypes_get_fielddesc("Z");

        parg = PyCArgObject_new(st);
        if (parg == NULL)
            return NULL;
        parg->pffi_type = &ffi_type_pointer;
        parg->tag = "Z";
        parg->obj = fd->setfunc(&parg->value, value, 0);
        if (parg->obj == NULL) {
            Py_DECREF(parg);
            return NULL;
        }
        return (PyObject *)parg;
    }
    res = PyObject_IsInstance(value, type);
    if (res == -1)
        return NULL;
    if (res) {
        return Py_NewRef(value);
    }
    if (ArrayObject_Check(st, value) || PointerObject_Check(st, value)) {
        /* c_wchar array instance or pointer(c_wchar(...)) */
        StgInfo *it;
        if (PyStgInfo_FromObject(st, value, &it) < 0) {
            return NULL;
        }
        assert(it); /* Cannot be NULL for pointer or array objects */
        StgInfo *info = NULL;
        if (it && it->proto) {
            if (PyStgInfo_FromType(st, it->proto, &info) < 0) {
                return NULL;
            }
        }
        if (info && (info->setfunc == _ctypes_get_fielddesc("u")->setfunc)) {
            return Py_NewRef(value);
        }
    }
    if (PyCArg_CheckExact(st, value)) {
        /* byref(c_char(...)) */
        PyCArgObject *a = (PyCArgObject *)value;
        StgInfo *info;
        if (PyStgInfo_FromObject(st, a->obj, &info) < 0) {
            return NULL;
        }
        if (info && (info->setfunc == _ctypes_get_fielddesc("u")->setfunc)) {
            return Py_NewRef(value);
        }
    }

    if (PyObject_GetOptionalAttr(value, &_Py_ID(_as_parameter_), &as_parameter) < 0) {
        return NULL;
    }
    if (as_parameter) {
        if (_Py_EnterRecursiveCall(" while processing _as_parameter_")) {
            Py_DECREF(as_parameter);
            return NULL;
        }
        value = c_wchar_p_from_param_object(type, cls, as_parameter);
        Py_DECREF(as_parameter);
        _Py_LeaveRecursiveCall();
        return value;
    }
    PyErr_Format(PyExc_TypeError,
                 "'%.200s' object cannot be interpreted "
                 "as ctypes.c_wchar_p", Py_TYPE(value)->tp_name);
    return NULL;
}

/*[clinic input]
_ctypes.c_wchar_p.from_param as c_wchar_p_from_param

    type: self
    cls: defining_class
    value: object
    /
[clinic start generated code]*/

static PyValue
c_wchar_p_from_param_impl(PyObject *type, PyTypeObject *cls,
                          PyValueBorrow value)
/*[clinic end generated code: output=09d220de70b30690 input=d322c7237a319607]*/
{
    PyObject *obj = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = c_wchar_p_from_param_object(type, cls, obj);
    Py_DECREF(obj);
    return _PyValue_FromObjectResult(res);
}

/* The parameter conversion works on objects; c_char_p_from_param_impl boxes an
   inline int or float once and calls this. */
static PyObject *
c_char_p_from_param_object(PyObject *type, PyTypeObject *cls, PyObject *value)
{
    PyObject *as_parameter;
    int res;
    if (value == Py_None) {
        Py_RETURN_NONE;
    }
    ctypes_state *st = get_module_state_by_class(cls->tp_base);
    if (PyBytes_Check(value)) {
        PyCArgObject *parg;
        struct fielddesc *fd = _ctypes_get_fielddesc("z");

        parg = PyCArgObject_new(st);
        if (parg == NULL)
            return NULL;
        parg->pffi_type = &ffi_type_pointer;
        parg->tag = "z";
        parg->obj = fd->setfunc(&parg->value, value, 0);
        if (parg->obj == NULL) {
            Py_DECREF(parg);
            return NULL;
        }
        return (PyObject *)parg;
    }
    res = PyObject_IsInstance(value, type);
    if (res == -1)
        return NULL;
    if (res) {
        return Py_NewRef(value);
    }
    if (ArrayObject_Check(st, value) || PointerObject_Check(st, value)) {
        /* c_char array instance or pointer(c_char(...)) */
        StgInfo *it;
        if (PyStgInfo_FromObject(st, value, &it) < 0) {
            return NULL;
        }
        assert(it); /* Cannot be NULL for pointer or array objects */
        StgInfo *info = NULL;
        if (it && it->proto) {
            if (PyStgInfo_FromType(st, it->proto, &info) < 0) {
                return NULL;
            }
        }
        if (info && (info->setfunc == _ctypes_get_fielddesc("c")->setfunc)) {
            return Py_NewRef(value);
        }
    }
    if (PyCArg_CheckExact(st, value)) {
        /* byref(c_char(...)) */
        PyCArgObject *a = (PyCArgObject *)value;
        StgInfo *info;
        if (PyStgInfo_FromObject(st, a->obj, &info) < 0) {
            return NULL;
        }
        if (info && (info->setfunc == _ctypes_get_fielddesc("c")->setfunc)) {
            return Py_NewRef(value);
        }
    }

    if (PyObject_GetOptionalAttr(value, &_Py_ID(_as_parameter_), &as_parameter) < 0) {
        return NULL;
    }
    if (as_parameter) {
        if (_Py_EnterRecursiveCall(" while processing _as_parameter_")) {
            Py_DECREF(as_parameter);
            return NULL;
        }
        value = c_char_p_from_param_object(type, cls, as_parameter);
        Py_DECREF(as_parameter);
        _Py_LeaveRecursiveCall();
        return value;
    }
    PyErr_Format(PyExc_TypeError,
                 "'%.200s' object cannot be interpreted "
                 "as ctypes.c_char_p", Py_TYPE(value)->tp_name);
    return NULL;
}

/*[clinic input]
_ctypes.c_char_p.from_param as c_char_p_from_param

    type: self
    cls: defining_class
    value: object
    /
[clinic start generated code]*/

static PyValue
c_char_p_from_param_impl(PyObject *type, PyTypeObject *cls,
                         PyValueBorrow value)
/*[clinic end generated code: output=2ba1b63940e6c6d8 input=6cf0d1b6bb4ede11]*/
{
    PyObject *obj = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = c_char_p_from_param_object(type, cls, obj);
    Py_DECREF(obj);
    return _PyValue_FromObjectResult(res);
}

/* The parameter conversion works on objects; c_void_p_from_param_impl boxes an
   inline int or float once and calls this. */
static PyObject *
c_void_p_from_param_object(PyObject *type, PyTypeObject *cls, PyObject *value)
{
    PyObject *as_parameter;
    int res;

/* None */
    if (value == Py_None) {
        Py_RETURN_NONE;
    }
    ctypes_state *st = get_module_state_by_class(cls->tp_base);

    /* Should probably allow buffer interface as well */
/* int, long */
    if (PyLong_Check(value)) {
        PyCArgObject *parg;
        struct fielddesc *fd = _ctypes_get_fielddesc("P");

        parg = PyCArgObject_new(st);
        if (parg == NULL)
            return NULL;
        parg->pffi_type = &ffi_type_pointer;
        parg->tag = "P";
        parg->obj = fd->setfunc(&parg->value, value, sizeof(void*));
        if (parg->obj == NULL) {
            Py_DECREF(parg);
            return NULL;
        }
        return (PyObject *)parg;
    }
    /* XXX struni: remove later */
/* bytes */
    if (PyBytes_Check(value)) {
        PyCArgObject *parg;
        struct fielddesc *fd = _ctypes_get_fielddesc("z");

        parg = PyCArgObject_new(st);
        if (parg == NULL)
            return NULL;
        parg->pffi_type = &ffi_type_pointer;
        parg->tag = "z";
        parg->obj = fd->setfunc(&parg->value, value, 0);
        if (parg->obj == NULL) {
            Py_DECREF(parg);
            return NULL;
        }
        return (PyObject *)parg;
    }
/* unicode */
    if (PyUnicode_Check(value)) {
        PyCArgObject *parg;
        struct fielddesc *fd = _ctypes_get_fielddesc("Z");

        parg = PyCArgObject_new(st);
        if (parg == NULL)
            return NULL;
        parg->pffi_type = &ffi_type_pointer;
        parg->tag = "Z";
        parg->obj = fd->setfunc(&parg->value, value, 0);
        if (parg->obj == NULL) {
            Py_DECREF(parg);
            return NULL;
        }
        return (PyObject *)parg;
    }
/* c_void_p instance (or subclass) */
    res = PyObject_IsInstance(value, type);
    if (res == -1)
        return NULL;
    if (res) {
        /* c_void_p instances */
        return Py_NewRef(value);
    }
/* ctypes array or pointer instance */
    if (ArrayObject_Check(st, value) || PointerObject_Check(st, value)) {
        /* Any array or pointer is accepted */
        return Py_NewRef(value);
    }
/* byref(...) */
    if (PyCArg_CheckExact(st, value)) {
        /* byref(c_xxx()) */
        PyCArgObject *a = (PyCArgObject *)value;
        if (strcmp(a->tag, "P") == 0) {
            return Py_NewRef(value);
        }
    }
/* function pointer */
    if (PyCFuncPtrObject_Check(st, value)) {
        PyCArgObject *parg;
        PyCFuncPtrObject *func;
        func = (PyCFuncPtrObject *)value;
        parg = PyCArgObject_new(st);
        if (parg == NULL)
            return NULL;
        parg->pffi_type = &ffi_type_pointer;
        parg->tag = "P";
        Py_INCREF(value);
        // Function pointers don't change their contents, no need to lock
        parg->value.p = *(void **)func->b_ptr;
        parg->obj = value;
        return (PyObject *)parg;
    }
/* c_char_p, c_wchar_p */
    StgInfo *stgi;
    if (PyStgInfo_FromObject(st, value, &stgi) < 0) {
        return NULL;
    }
    if (stgi
        && CDataObject_Check(st, value)
        && stgi->proto
        && PyUnicode_Check(stgi->proto))
    {
        PyCArgObject *parg;

        switch (PyUnicode_AsUTF8(stgi->proto)[0]) {
        case 'z': /* c_char_p */
        case 'Z': /* c_wchar_p */
            parg = PyCArgObject_new(st);
            if (parg == NULL)
                return NULL;
            parg->pffi_type = &ffi_type_pointer;
            parg->tag = "Z";
            parg->obj = Py_NewRef(value);
            /* Remember: b_ptr points to where the pointer is stored! */
            Py_BEGIN_CRITICAL_SECTION(value);
            parg->value.p = *(void **)_CDataObject_CAST(value)->b_ptr;
            Py_END_CRITICAL_SECTION();
            return (PyObject *)parg;
        }
    }

    if (PyObject_GetOptionalAttr(value, &_Py_ID(_as_parameter_), &as_parameter) < 0) {
        return NULL;
    }
    if (as_parameter) {
        if (_Py_EnterRecursiveCall(" while processing _as_parameter_")) {
            Py_DECREF(as_parameter);
            return NULL;
        }
        value = c_void_p_from_param_object(type, cls, as_parameter);
        Py_DECREF(as_parameter);
        _Py_LeaveRecursiveCall();
        return value;
    }
    PyErr_Format(PyExc_TypeError,
                 "'%.200s' object cannot be interpreted "
                 "as ctypes.c_void_p", Py_TYPE(value)->tp_name);
    return NULL;
}

/*[clinic input]
_ctypes.c_void_p.from_param as c_void_p_from_param

    type: self
    cls: defining_class
    value: object
    /
[clinic start generated code]*/

static PyValue
c_void_p_from_param_impl(PyObject *type, PyTypeObject *cls,
                         PyValueBorrow value)
/*[clinic end generated code: output=16be8d8207aa653f input=0e8b343fc19c77d4]*/
{
    PyObject *obj = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = c_void_p_from_param_object(type, cls, obj);
    Py_DECREF(obj);
    return _PyValue_FromObjectResult(res);
}

static int
set_stginfo_ffi_type_pointer(StgInfo *stginfo, struct fielddesc *fmt)
{
#if defined(_Py_FFI_SUPPORT_C_COMPLEX)
    if (!fmt->pffi_type->elements) {
        stginfo->ffi_type_pointer = *fmt->pffi_type;
    }
    else {
        /* From primitive types - only complex types have the elements
           struct field as non-NULL (two element array). */
        assert(fmt->pffi_type->type == FFI_TYPE_COMPLEX);
        const size_t els_size = 2 * sizeof(ffi_type *);
        stginfo->ffi_type_pointer.size = fmt->pffi_type->size;
        stginfo->ffi_type_pointer.alignment = fmt->pffi_type->alignment;
        stginfo->ffi_type_pointer.type = fmt->pffi_type->type;
        stginfo->ffi_type_pointer.elements = PyMem_Malloc(els_size);
        if (!stginfo->ffi_type_pointer.elements) {
            PyErr_NoMemory();
            return -1;
        }
        memcpy(stginfo->ffi_type_pointer.elements,
               fmt->pffi_type->elements, els_size);
    }
#else
    assert(!fmt->pffi_type->elements);
    stginfo->ffi_type_pointer = *fmt->pffi_type;
#endif
    return 0;
}

static PyMethodDef c_void_p_methods[] = {C_VOID_P_FROM_PARAM_METHODDEF {0}};
static PyMethodDef c_char_p_methods[] = {C_CHAR_P_FROM_PARAM_METHODDEF {0}};
static PyMethodDef c_wchar_p_methods[] = {C_WCHAR_P_FROM_PARAM_METHODDEF {0}};

static PyObject *CreateSwappedType(ctypes_state *st, PyTypeObject *type,
                                   PyObject *args, PyObject *kwds,
                                   PyObject *proto, struct fielddesc *fmt)
{
    PyTypeObject *result;
    PyValue name_v = PyTuple_GetValue(args, 0);
    PyObject *name = PyValue_IsNull(name_v) ? NULL : _PyValue_AsObjectStealAt(name_v, BOX_SITE_TUPLE);
    if (name == NULL) {
        return NULL;
    }
    PyObject *newname;
    PyObject *swapped_args;
    Py_ssize_t i;

    swapped_args = PyTuple_New(PyTuple_GET_SIZE(args));
    if (!swapped_args) {
        Py_DECREF(name);
        return NULL;
    }

    assert(st->swapped_suffix != NULL);
    newname = PyUnicode_Concat(name, st->swapped_suffix);
    Py_DECREF(name);
    if (newname == NULL) {
        Py_DECREF(swapped_args);
        return NULL;
    }

    PyTuple_SET_VALUE(swapped_args, 0, PyValue_PrepareOwned(newname));
    for (i=1; i<PyTuple_GET_SIZE(args); ++i) {
        PyValue v_v = PyTuple_GetValue(args, i);
        PyObject *v = PyValue_IsNull(v_v) ? NULL : _PyValue_AsObjectStealAt(v_v, BOX_SITE_TUPLE);
        if (v == NULL) {
            Py_DECREF(swapped_args);
            return NULL;
        }
        PyTuple_SET_VALUE(swapped_args, i, PyValue_PrepareOwned(v));
    }

    /* create the new instance (which is a class,
       since we are a metatype!) */
    result = (PyTypeObject *)PyType_Type.tp_new(type, swapped_args, kwds);
    Py_DECREF(swapped_args);
    if (result == NULL)
        return NULL;

    StgInfo *stginfo = PyStgInfo_Init(st, result);
    if (!stginfo) {
        Py_DECREF(result);
        return NULL;
    }
    if (set_stginfo_ffi_type_pointer(stginfo, fmt)) {
        Py_DECREF(result);
        return NULL;
    }
    stginfo->align = fmt->pffi_type->alignment;
    stginfo->length = 0;
    stginfo->size = fmt->pffi_type->size;
    stginfo->setfunc = fmt->setfunc_swapped;
    stginfo->getfunc = fmt->getfunc_swapped;

    stginfo->proto = Py_NewRef(proto);

    return (PyObject *)result;
}

static PyCArgObject *
PyCSimpleType_paramfunc(ctypes_state *st, CDataObject *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    const char *fmt;
    PyCArgObject *parg;
    struct fielddesc *fd;

    StgInfo *info;
    if (PyStgInfo_FromObject(st, (PyObject *)self, &info) < 0) {
        return NULL;
    }
    assert(info); /* Cannot be NULL for CDataObject instances */
    fmt = PyUnicode_AsUTF8(info->proto);
    assert(fmt);

    fd = _ctypes_get_fielddesc(fmt);
    assert(fd);

    parg = PyCArgObject_new(st);
    if (parg == NULL)
        return NULL;

    assert(strcmp(fd->code, fmt) == 0);
    parg->tag = fd->code;
    parg->pffi_type = fd->pffi_type;
    parg->obj = Py_NewRef(self);
    memcpy(&parg->value, self->b_ptr, self->b_size);
    return parg;
}


static int
PyCSimpleType_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *proto;
    const char *proto_str;
    PyMethodDef *ml;
    struct fielddesc *fmt;

    if (PyType_Type.tp_init(self, args, kwds) < 0) {
        return -1;
    }
    if (PyObject_GetOptionalAttr(self, &_Py_ID(_type_), &proto) < 0) {
        return -1;
    }
    if (!proto) {
        PyErr_SetString(PyExc_AttributeError,
                        "class must define a '_type_' attribute");
  error:
        Py_XDECREF(proto);
        return -1;
    }
    if (PyUnicode_Check(proto)) {
        proto_str = PyUnicode_AsUTF8(proto);
        if (!proto_str)
            goto error;
    } else {
        PyErr_SetString(PyExc_TypeError,
            "class must define a '_type_' string attribute");
        goto error;
    }
    fmt = _ctypes_get_fielddesc(proto_str);
    if (!fmt) {
        const char *complex_formats = _ctypes_get_complex_type_formats();
        if (complex_formats) {
            PyErr_Format(PyExc_AttributeError,
                         "class must define a '_type_' attribute which must be\n"
                         "one of these characters: '%s',\n"
                         "or one of these strings: %s.",
                         _ctypes_get_simple_type_chars(),
                         complex_formats);
        }
        else {
            PyErr_Format(PyExc_AttributeError,
                         "class must define a '_type_' attribute which must be\n"
                         "one of these characters: '%s'.\n",
                         _ctypes_get_simple_type_chars());
        }
        goto error;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *stginfo = PyStgInfo_Init(st, (PyTypeObject *)self);
    if (!stginfo) {
        goto error;
    }
    if (set_stginfo_ffi_type_pointer(stginfo, fmt)) {
        goto error;
    }
    stginfo->align = fmt->pffi_type->alignment;
    stginfo->length = 0;
    stginfo->size = fmt->pffi_type->size;
    stginfo->setfunc = fmt->setfunc;
    stginfo->getfunc = fmt->getfunc;
#ifdef WORDS_BIGENDIAN
    stginfo->format = _ctypes_alloc_format_string_for_type(proto_str, 1);
#else
    stginfo->format = _ctypes_alloc_format_string_for_type(proto_str, 0);
#endif
    if (stginfo->format == NULL) {
        Py_DECREF(proto);
        return -1;
    }

    stginfo->paramfunc = PyCSimpleType_paramfunc;
/*
    if (self->tp_base != st->Simple_Type) {
        stginfo->setfunc = NULL;
        stginfo->getfunc = NULL;
    }
*/

    /* This consumes the refcount on proto which we have */
    stginfo->proto = proto;

    /* Install from_param class methods in ctypes base classes.
       Overrides the PyCSimpleType_from_param generic method.
     */
    if (((PyTypeObject *)self)->tp_base == st->Simple_Type) {
        switch (*proto_str) {
        case 'z': /* c_char_p */
            ml = c_char_p_methods;
            stginfo->flags |= TYPEFLAG_ISPOINTER;
            break;
        case 'Z':
            if (proto_str[1] == '\0') {
                /* "Z": c_wchar_p */
                ml = c_wchar_p_methods;
                stginfo->flags |= TYPEFLAG_ISPOINTER;
            }
            else {
                ml = NULL;
            }
            break;
        case 'P': /* c_void_p */
            ml = c_void_p_methods;
            stginfo->flags |= TYPEFLAG_ISPOINTER;
            break;
        case 's':
        case 'X':
        case 'O':
            ml = NULL;
            stginfo->flags |= TYPEFLAG_ISPOINTER;
            break;
        default:
            ml = NULL;
            break;
        }

        if (ml) {
            PyObject *meth;
            int x;
            meth = PyDescr_NewClassMethod((PyTypeObject*)self, ml);
            if (!meth) {
                return -1;
            }
            PyObject *name = PyUnicode_FromString(ml->ml_name);
            if (name == NULL) {
                Py_DECREF(meth);
                return -1;
            }
            PyUnicode_InternInPlace(&name);
            x = PyDict_SetValue(((PyTypeObject*)self)->tp_dict, PyValue_FromObjectBorrow(name), PyValue_FromObjectBorrow(meth));
            Py_DECREF(name);
            Py_DECREF(meth);
            if (x == -1) {
                return -1;
            }
        }
    }

    PyTypeObject *type = Py_TYPE(self);
    if (type == st->PyCSimpleType_Type
        && fmt->setfunc_swapped
        && fmt->getfunc_swapped)
    {
        PyObject *swapped = CreateSwappedType(st, type, args, kwds,
                                              proto, fmt);
        if (swapped == NULL) {
            return -1;
        }
        StgInfo *sw_info;
        if (PyStgInfo_FromType(st, swapped, &sw_info) < 0) {
            Py_DECREF(swapped);
            return -1;
        }
        assert(sw_info);
#ifdef WORDS_BIGENDIAN
        PyObject_SetAttrString(self, "__ctype_le__", swapped);
        PyObject_SetAttrString(self, "__ctype_be__", self);
        PyObject_SetAttrString(swapped, "__ctype_be__", self);
        PyObject_SetAttrString(swapped, "__ctype_le__", swapped);
        /* We are creating the type for the OTHER endian */
        sw_info->format = _ctypes_alloc_format_string("<", stginfo->format+1);
#else
        PyObject_SetAttrString(self, "__ctype_be__", swapped);
        PyObject_SetAttrString(self, "__ctype_le__", self);
        PyObject_SetAttrString(swapped, "__ctype_le__", self);
        PyObject_SetAttrString(swapped, "__ctype_be__", swapped);
        /* We are creating the type for the OTHER endian */
        sw_info->format = _ctypes_alloc_format_string(">", stginfo->format+1);
#endif
        Py_DECREF(swapped);
        if (PyErr_Occurred()) {
            return -1;
        }
    };

    return 0;
}

/*
 * This is a *class method*.
 * Convert a parameter into something that ConvParam can handle.
 */

/* The parameter conversion works on objects; PyCSimpleType_from_param_impl boxes an
   inline int or float once and calls this. */
static PyObject *
PyCSimpleType_from_param_object(PyObject *type, PyTypeObject *cls, PyObject *value)
{
    const char *fmt;
    PyCArgObject *parg;
    struct fielddesc *fd;
    PyObject *as_parameter;
    int res;

    /* If the value is already an instance of the requested type,
       we can use it as is */
    res = PyObject_IsInstance(value, type);
    if (res == -1)
        return NULL;
    if (res) {
        return Py_NewRef(value);
    }

    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *info;
    if (PyStgInfo_FromType(st, type, &info) < 0) {
        return NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return NULL;
    }

    /* I think we can rely on this being a one-character string */
    fmt = PyUnicode_AsUTF8(info->proto);
    assert(fmt);

    fd = _ctypes_get_fielddesc(fmt);
    assert(fd);

    parg = PyCArgObject_new(st);
    if (parg == NULL)
        return NULL;

    assert(strcmp(fd->code, fmt) == 0);
    parg->tag = fd->code;
    parg->pffi_type = fd->pffi_type;
    if (fd->setfunc == _ctypes_get_fielddesc("O")->setfunc) {
        /* Transient FFI call parameter: PyCArgObject.obj retains a direct C
         * PyObject* strong ref to value (never unboxed to PyValue), so do not
         * intern transient inline values into CDataInlineBoxCache. */
        *(PyObject **)&parg->value = value;
        parg->obj = Py_NewRef(value);
    }
    else {
        parg->obj = fd->setfunc(&parg->value, value, info->size);
    }
    if (parg->obj)
        return (PyObject *)parg;
    PyObject *exc = PyErr_GetRaisedException();
    Py_DECREF(parg);

    if (PyObject_GetOptionalAttr(value, &_Py_ID(_as_parameter_), &as_parameter) < 0) {
        Py_XDECREF(exc);
        return NULL;
    }
    if (as_parameter) {
        if (_Py_EnterRecursiveCall(" while processing _as_parameter_")) {
            Py_DECREF(as_parameter);
            Py_XDECREF(exc);
            return NULL;
        }
        value = PyCSimpleType_from_param_object(type, cls, as_parameter);
        Py_DECREF(as_parameter);
        Py_XDECREF(exc);
        _Py_LeaveRecursiveCall();
        return value;
    }
    if (exc) {
        PyErr_SetRaisedException(exc);
    }
    else {
        PyErr_SetString(PyExc_TypeError, "wrong type");
    }
    return NULL;
}

/*[clinic input]
_ctypes.PyCSimpleType.from_param as PyCSimpleType_from_param

    type: self
    cls: defining_class
    value: object
    /

Convert a Python object into a function call parameter.
[clinic start generated code]*/

static PyValue
PyCSimpleType_from_param_impl(PyObject *type, PyTypeObject *cls,
                              PyValueBorrow value)
/*[clinic end generated code: output=3ef8475e8ad57a3a input=61cc48ce3a87a570]*/
{
    PyObject *obj = _PyValue_AsObjectAt(value, BOX_SITE_PARSER);
    if (obj == NULL) {
        return PyValue_NULL;
    }
    PyObject *res = PyCSimpleType_from_param_object(type, cls, obj);
    Py_DECREF(obj);
    return _PyValue_FromObjectResult(res);
}

static PyMethodDef PyCSimpleType_methods[] = {
    PYCSIMPLETYPE_FROM_PARAM_METHODDEF
    CDATATYPE_FROM_ADDRESS_METHODDEF
    CDATATYPE_FROM_BUFFER_METHODDEF
    CDATATYPE_FROM_BUFFER_COPY_METHODDEF
    CDATATYPE_IN_DLL_METHODDEF
    { NULL, NULL },
};

static PyType_Slot pycsimple_type_slots[] = {
    {Py_tp_doc, PyDoc_STR("metatype for the PyCSimpleType Objects")},
    {Py_tp_methods, PyCSimpleType_methods},
    {Py_tp_init, PyCSimpleType_init},
    {0, NULL},
};

static PyType_Spec pycsimple_type_spec = {
    .name = "_ctypes.PyCSimpleType",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycsimple_type_slots,
};

/******************************************************************/
/*
  PyCFuncPtrType_Type
 */

static PyObject *
converters_from_argtypes(ctypes_state *st, PyObject *ob)
{
    PyObject *converters;
    Py_ssize_t i;

    ob = _PyValue_SequenceTuple(PyValue_FromObjectBorrow(ob)); /* new reference */
    if (!ob) {
        PyErr_SetString(PyExc_TypeError,
                        "_argtypes_ must be a sequence of types");
        return NULL;
    }

    Py_ssize_t nArgs = PyTuple_GET_SIZE(ob);
    if (nArgs > CTYPES_MAX_ARGCOUNT) {
        Py_DECREF(ob);
        PyErr_Format(st->PyExc_ArgError,
                     "_argtypes_ has too many arguments (%zi), maximum is %i",
                     nArgs, CTYPES_MAX_ARGCOUNT);
        return NULL;
    }

    converters = PyTuple_New(nArgs);
    if (!converters) {
        Py_DECREF(ob);
        return NULL;
    }

    /* I have to check if this is correct. Using c_char, which has a size
       of 1, will be assumed to be pushed as only one byte!
       Aren't these promoted to integers by the C compiler and pushed as 4 bytes?
    */

    for (i = 0; i < nArgs; ++i) {
        PyObject *cnv;
        PyValue tp_v = PyTuple_GetValue(ob, i);
        PyObject *tp = PyValue_IsNull(tp_v) ? NULL : _PyValue_AsObjectStealAt(tp_v, BOX_SITE_TUPLE);
        if (tp == NULL) {
            Py_DECREF(converters);
            Py_DECREF(ob);
            return NULL;
        }
/*
 *      The following checks, relating to bpo-16575 and bpo-16576, have been
 *      disabled. The reason is that, although there is a definite problem with
 *      how libffi handles unions (https://github.com/libffi/libffi/issues/33),
 *      there are numerous libraries which pass structures containing unions
 *      by values - especially on Windows but examples also exist on Linux
 *      (https://bugs.python.org/msg359834).
 *
 *      It may not be possible to get proper support for unions and bitfields
 *      until support is forthcoming in libffi, but for now, adding the checks
 *      has caused problems in otherwise-working software, which suggests it
 *      is better to disable the checks.
 *
 *      Although specific examples reported relate specifically to unions and
 *      not bitfields, the bitfields check is also being disabled as a
 *      precaution.

        StgInfo *stginfo;
        if (PyStgInfo_FromType(st, tp, &stginfo) < 0) {
            return -1;
        }

        // TYPEFLAG_HASUNION and TYPEFLAG_HASBITFIELD used to be set
        // if there were any unions/bitfields;
        // if the check is re-enabled we either need to loop here or
        // restore the flag
        if (stginfo != NULL) {
            if (stginfo->flags & TYPEFLAG_HASUNION) {
                Py_DECREF(converters);
                Py_DECREF(ob);
                if (!PyErr_Occurred()) {
                    PyErr_Format(PyExc_TypeError,
                                 "item %zd in _argtypes_ passes a union by "
                                 "value, which is unsupported.",
                                 i + 1);
                }
                return NULL;
            }
            if (stginfo->flags & TYPEFLAG_HASBITFIELD) {
                Py_DECREF(converters);
                Py_DECREF(ob);
                if (!PyErr_Occurred()) {
                    PyErr_Format(PyExc_TypeError,
                                 "item %zd in _argtypes_ passes a struct/"
                                 "union with a bitfield by value, which is "
                                 "unsupported.",
                                 i + 1);
                }
                return NULL;
            }
        }
 */

        int found = PyObject_GetOptionalAttr(tp, &_Py_ID(from_param), &cnv);
        Py_DECREF(tp);
        if (found <= 0) {
            Py_DECREF(converters);
            Py_DECREF(ob);
            if (!PyErr_Occurred()) {
                PyErr_Format(PyExc_TypeError,
                             "item %zd in _argtypes_ has no from_param method",
                             i+1);
            }
            return NULL;
        }
        PyTuple_SET_VALUE(converters, i, PyValue_PrepareOwned(cnv));
    }
    Py_DECREF(ob);
    return converters;
}

static int
make_funcptrtype_dict(ctypes_state *st, PyObject *attrdict, StgInfo *stginfo)
{
    PyObject *ob;
    PyObject *converters = NULL;

    stginfo->align = _ctypes_get_fielddesc("P")->pffi_type->alignment;
    stginfo->length = 1;
    stginfo->size = sizeof(void *);
    stginfo->setfunc = NULL;
    stginfo->getfunc = NULL;
    stginfo->ffi_type_pointer = ffi_type_pointer;

    PyValue ob_v;
    int rc_dict = PyDict_GetValue(attrdict, PyValue_FromObjectBorrow(&_Py_ID(_flags_)), &ob_v);
    ob = NULL;
    if (rc_dict > 0 && (ob = _PyValue_AsObjectStealAt(ob_v, BOX_SITE_DICT)) == NULL) {
        rc_dict = -1;
    }
    if (rc_dict < 0) {
        return -1;
    }
    if (!ob || !PyLong_Check(ob)) {
        PyErr_SetString(PyExc_TypeError,
                "class must define _flags_ which must be an integer");
        Py_XDECREF(ob);
        return -1;
    }
    stginfo->flags = _PyValue_AsUnsignedLongMask(PyValue_FromObjectBorrow(ob)) | TYPEFLAG_ISPOINTER;
    Py_DECREF(ob);

    /* _argtypes_ is optional... */
    rc_dict = PyDict_GetValue(attrdict, PyValue_FromObjectBorrow(&_Py_ID(_argtypes_)), &ob_v);
    ob = NULL;
    if (rc_dict > 0 && (ob = _PyValue_AsObjectStealAt(ob_v, BOX_SITE_DICT)) == NULL) {
        rc_dict = -1;
    }
    if (rc_dict < 0) {
        return -1;
    }
    if (ob) {
        converters = converters_from_argtypes(st, ob);
        if (!converters) {
            Py_DECREF(ob);
            return -1;
        }
        stginfo->argtypes = ob;
        stginfo->converters = converters;
    }

    rc_dict = PyDict_GetValue(attrdict, PyValue_FromObjectBorrow(&_Py_ID(_restype_)), &ob_v);
    ob = NULL;
    if (rc_dict > 0 && (ob = _PyValue_AsObjectStealAt(ob_v, BOX_SITE_DICT)) == NULL) {
        rc_dict = -1;
    }
    if (rc_dict < 0) {
        return -1;
    }
    if (ob) {
        StgInfo *info;
        if (PyStgInfo_FromType(st, ob, &info) < 0) {
            Py_DECREF(ob);
            return -1;
        }
        if (ob != Py_None && !info && !PyCallable_Check(ob)) {
            PyErr_SetString(PyExc_TypeError,
                "_restype_ must be a type, a callable, or None");
            Py_DECREF(ob);
            return -1;
        }
        stginfo->restype = ob;
        if (PyObject_GetOptionalAttr(ob, &_Py_ID(_check_retval_),
                                   &stginfo->checker) < 0)
        {
            return -1;
        }
    }
/* XXX later, maybe.
    rc_dict = PyDict_GetValue(attrdict, PyValue_FromObjectBorrow(&_Py_ID(_errcheck_)), &ob_v);
    ob = NULL;
    if (rc_dict > 0 && (ob = _PyValue_AsObjectStealAt(ob_v, BOX_SITE_DICT)) == NULL) {
        rc_dict = -1;
    }
    if (rc_dict < 0) {
        return -1;
    }
    if (ob) {
        if (!PyCallable_Check(ob)) {
            PyErr_SetString(PyExc_TypeError,
                "_errcheck_ must be callable");
            Py_DECREF(ob);
            return -1;
        }
        stginfo->errcheck = ob;
    }
*/
    return 0;
}

static PyCArgObject *
PyCFuncPtrType_paramfunc(ctypes_state *st, CDataObject *self)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    PyCArgObject *parg;

    parg = PyCArgObject_new(st);
    if (parg == NULL)
        return NULL;

    parg->tag = "P";
    parg->pffi_type = &ffi_type_pointer;
    parg->obj = Py_NewRef(self);
    parg->value.p = *(void **)self->b_ptr;
    return parg;
}

static int
PyCFuncPtrType_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *attrdict = PyType_GetDict((PyTypeObject *)self);
    if (!attrdict) {
        return -1;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(self));
    StgInfo *stginfo = PyStgInfo_Init(st, (PyTypeObject *)self);
    if (!stginfo) {
        Py_DECREF(attrdict);
        return -1;
    }

    stginfo->paramfunc = PyCFuncPtrType_paramfunc;

    /* We do NOT expose the function signature in the format string.  It
       is impossible, generally, because the only requirement for the
       argtypes items is that they have a .from_param method - we do not
       know the types of the arguments (although, in practice, most
       argtypes would be a ctypes type).
    */
    stginfo->format = _ctypes_alloc_format_string(NULL, "X{}");
    if (stginfo->format == NULL) {
        Py_DECREF(attrdict);
        return -1;
    }
    stginfo->flags |= TYPEFLAG_ISPOINTER;

    if (make_funcptrtype_dict(st, attrdict, stginfo) < 0) {
        Py_DECREF(attrdict);
        return -1;
    }

    Py_DECREF(attrdict);
    return 0;
}

static PyType_Slot pycfuncptr_type_slots[] = {
    {Py_tp_doc, PyDoc_STR("metatype for C function pointers")},
    {Py_tp_methods, CDataType_methods},
    {Py_tp_init, PyCFuncPtrType_init},
    {0, NULL},
};

static PyType_Spec pycfuncptr_type_spec = {
    .name = "_ctypes.PyCFuncPtrType",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycfuncptr_type_slots,
};


/*****************************************************************
 * Code to keep needed objects alive
 */

_Static_assert(offsetof(CDataObject, b_objects) ==
               offsetof(PyCFuncPtrObject, b_objects),
               "CDataObject and PyCFuncPtrObject b_objects offset mismatch");
_Static_assert(offsetof(CDataObject, b_gen) ==
               offsetof(PyCFuncPtrObject, b_gen),
               "CDataObject and PyCFuncPtrObject b_gen offset mismatch");
_Static_assert(offsetof(CDataObject, b_owned_prev) ==
               offsetof(PyCFuncPtrObject, b_owned_prev),
               "CDataObject and PyCFuncPtrObject b_owned_prev offset mismatch");
_Static_assert(offsetof(CDataObject, b_owned_next) ==
               offsetof(PyCFuncPtrObject, b_owned_next),
               "CDataObject and PyCFuncPtrObject b_owned_next offset mismatch");
_Static_assert(offsetof(CDataObject, b_cache) ==
               offsetof(PyCFuncPtrObject, b_cache),
               "CDataObject and PyCFuncPtrObject b_cache offset mismatch");
_Static_assert(offsetof(CDataObject, b_value) ==
               offsetof(PyCFuncPtrObject, b_value),
               "CDataObject and PyCFuncPtrObject b_value offset mismatch");

/* Per-interpreter intern cache for C-exported mortal inline PyObject* boxes
 * (int51 or non-NaN float64), with interpreter-lifetime teardown and
 * amortized O(1) mark-and-sweep eviction.
 *
 * When O_set() writes a raw PyObject* for an inline PyValue into C memory,
 * Python containers (including b_objects dicts) unbox exact ints/floats to
 * inline PyValue representations without retaining a strong ref to the
 * temporary heap box.  Interning by exact PyValue bit pattern (val.bits —
 * which distinguishes +0.0 vs -0.0 and every int51 value; NaNs are already
 * heap PyFloatObjects) preserves raw C pointers across from_buffer_copy,
 * memmove, cast() shared-dict key collisions, and _ctypes module reloads.
 *
 * Lifetime & bounded memory guarantees:
 *   - Transient FFI calls (from_param) and callback returns (restype=py_object)
 *     bypass interning completely because PyCArgObject.obj / the C caller
 *     directly owns the heap PyObject*.
 *   - Cache lifetime is bound to the interpreter via PyUnstable_AtExit() rather
 *     than _ctypes module_free(), so unloading _ctypes while backing buffers
 *     (e.g. from_buffer bytearrays + saved _objects) remain alive never frees
 *     exported boxes prematurely.
 *   - Every owned CDataObject (b_needsfree != 0) is linked intrusively into
 *     cache->owned_cdatas, and external writable memoryviews written via O_set
 *     / pointer-containing from_buffer() are tracked via weakrefs in
 *     cache->tracked_mvs.
 *   - When cache->used reaches cache->sweep_threshold, an amortized mark-and-
 *     sweep marks entries with Py_REFCNT(box) > 1 or referenced by raw words
 *     in owned_cdatas / live tracked_mvs, evicts unreachable boxes (shrinking
 *     the hash table if over-allocated), and updates sweep_threshold =
 *     max(1024, kept * 2).  Never touches b_needsfree == 0 from_address memory.
 *   - gc_verify() marks all cached boxes and tracked weakrefs via a
 *     PyDict_Type extra trace-traverse hook keyed on interp->sysdict, so there
 *     are zero verifier holes both before and after sys.modules.pop("_ctypes").
 */

#define CDATA_INLINE_BOX_MIN_SWEEP_THRESHOLD 1024

typedef struct {
    uintptr_t bits; /* 0 = empty; otherwise inline PyValue bits (>= Py_DOUBLE_OFFSET) */
    PyObject *box;  /* strong ref to canonical mortal PyLongObject / PyFloatObject */
    uint8_t mark;   /* transient mark bit used during mark-and-sweep */
} CDataInlineBoxSlot;

struct _CDataInlineBoxCache {
    struct _CDataInlineBoxCache *next;
    PyInterpreterState *interp;
    size_t module_refs;        /* number of live _ctypes module instances in interp */
    int atexit_registered;     /* 1 once PyUnstable_AtExit(interp, ...) succeeded */
    int has_unaligned_store;   /* 1 if O_set ever wrote to a non-word-aligned ptr */
    int sweeping;              /* re-entrancy guard during sweep */
    CDataInlineBoxSlot *slots;
    size_t capacity;
    size_t used;
    size_t sweep_threshold;
    CDataObject *owned_cdatas; /* intrusive doubly-linked list of b_needsfree != 0 */
    PyObject **tracked_mvs;    /* weakrefs to PyMemoryViewObjects from from_buffer */
    size_t tracked_mvs_len;
    size_t tracked_mvs_cap;
    uint64_t tracked_mvs_gen;
};

struct _KeepRefFrame {
    struct _KeepRefFrame *prev;
    PyThreadState *tstate;     /* owning thread for strictly-nested rollback restore */
    PyObject *b_objects;       /* borrowed exact dict */
    const char *key;
    size_t key_len;
    CDataObject *loc_root;     /* owned root if write is in owned buffer, else NULL */
    uintptr_t loc_addr;        /* offset in loc_root if loc_root != NULL, else (uintptr_t)ptr */
    size_t loc_size;           /* byte length of the C memory write */
    int stored;                /* 0: pending, 1: published, -1: aborted pre-store */
    int loc_superseded;        /* committed inner write overlapped [loc_addr, loc_addr + loc_size) */
};

static PyMutex ctypes_inline_box_caches_lock = {0};
static CDataInlineBoxCache *ctypes_inline_box_caches = NULL;

void
_ctypes_inline_box_cache_lock(void)
{
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
}

void
_ctypes_inline_box_cache_unlock(void)
{
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
}

static inline size_t
ctypes_inline_box_hash_bits(uintptr_t bits)
{
    uint64_t x = (uint64_t)bits;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33;
    return (size_t)x;
}

static void
ctypes_inline_box_cache_link_cdata(CDataInlineBoxCache *cache, CDataObject *obj)
{
    if (cache == NULL || obj == NULL) {
        return;
    }
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    assert(obj->b_cache == NULL &&
           obj->b_owned_prev == NULL &&
           obj->b_owned_next == NULL);
    CDataObject *head = cache->owned_cdatas;
    obj->b_owned_prev = NULL;
    obj->b_owned_next = head;
    if (head != NULL) {
        head->b_owned_prev = obj;
    }
    cache->owned_cdatas = obj;
    FT_ATOMIC_STORE_PTR_RELEASE(obj->b_cache, cache);
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
}

static void
ctypes_inline_box_cache_unlink_cdata(CDataObject *obj)
{
    if (FT_ATOMIC_LOAD_PTR_ACQUIRE(obj->b_cache) == NULL) {
        return;
    }
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    CDataInlineBoxCache *cache = obj->b_cache;
    if (cache != NULL) {
        if (obj->b_owned_prev != NULL) {
            obj->b_owned_prev->b_owned_next = obj->b_owned_next;
        }
        else {
            assert(cache->owned_cdatas == obj);
            cache->owned_cdatas = obj->b_owned_next;
        }
        if (obj->b_owned_next != NULL) {
            obj->b_owned_next->b_owned_prev = obj->b_owned_prev;
        }
        obj->b_owned_prev = NULL;
        obj->b_owned_next = NULL;
        FT_ATOMIC_STORE_PTR_RELEASE(obj->b_cache, NULL);
    }
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
}

static void
ctypes_inline_box_cache_mark_unaligned(CDataInlineBoxCache *cache)
{
    if (cache == NULL) {
        return;
    }
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    cache->has_unaligned_store = 1;
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
}

static int
ctypes_inline_box_cache_has_entries(CDataInlineBoxCache *cache)
{
    if (cache == NULL) {
        return 0;
    }
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    int has = (cache->used > 0);
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
    return has;
}

static int
ctypes_inline_box_cache_track_mv(CDataInlineBoxCache *cache, PyObject *mv)
{
    if (cache == NULL || mv == NULL || !PyMemoryView_Check(mv)) {
        return 0;
    }
    PyObject *wr = PyWeakref_NewRef(mv, NULL);
    if (wr == NULL) {
        return -1;
    }
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    /* Callback-less PyWeakref_NewRef() returns the singleton weakref for mv,
     * so pointer equality deduplicates repeated writes into the same view.
     * Scan backwards so hot repeated writes hit at len - 1 in O(1). */
    for (size_t i = cache->tracked_mvs_len; i > 0; i--) {
        if (cache->tracked_mvs[i - 1] == wr) {
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            Py_DECREF(wr);
            return 0;
        }
    }
    if (cache->tracked_mvs_len == cache->tracked_mvs_cap) {
        size_t new_cap = (cache->tracked_mvs_cap == 0)
            ? 8
            : cache->tracked_mvs_cap * 2;
        if (new_cap > SIZE_MAX / sizeof(PyObject *)) {
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            Py_DECREF(wr);
            PyErr_NoMemory();
            return -1;
        }
        PyObject **new_arr = PyMem_RawRealloc(
            cache->tracked_mvs, new_cap * sizeof(PyObject *));
        if (new_arr == NULL) {
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            Py_DECREF(wr);
            PyErr_NoMemory();
            return -1;
        }
        cache->tracked_mvs = new_arr;
        cache->tracked_mvs_cap = new_cap;
    }
    cache->tracked_mvs[cache->tracked_mvs_len++] = wr; /* steals ref */
    cache->tracked_mvs_gen++;
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
    return 0;
}

static void
ctypes_inline_box_cache_destroy_unlocked(CDataInlineBoxCache *cache,
                                         CDataInlineBoxSlot *slots,
                                         size_t capacity,
                                         PyObject **tracked_mvs,
                                         size_t tracked_mvs_len)
{
    if (slots != NULL) {
        for (size_t i = 0; i < capacity; i++) {
            if (slots[i].bits != 0) {
                Py_XDECREF(slots[i].box);
            }
        }
        PyMem_RawFree(slots);
    }
    if (tracked_mvs != NULL) {
        for (size_t i = 0; i < tracked_mvs_len; i++) {
            Py_XDECREF(tracked_mvs[i]);
        }
        PyMem_RawFree(tracked_mvs);
    }
    PyMem_RawFree(cache);
}

static void
ctypes_inline_box_cache_atexit(void *data)
{
    CDataInlineBoxCache *cache = (CDataInlineBoxCache *)data;
    if (cache == NULL) {
        return;
    }
    CDataInlineBoxSlot *slots = NULL;
    size_t capacity = 0;
    PyObject **tracked_mvs = NULL;
    size_t tracked_mvs_len = 0;

    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    CDataInlineBoxCache **pp = &ctypes_inline_box_caches;
    while (*pp != NULL) {
        if (*pp == cache) {
            *pp = cache->next;
            break;
        }
        pp = &(*pp)->next;
    }
    cache->next = NULL;

    /* Detach any remaining CDataObjects (e.g. still in GC cycles collected
     * right after _PyAtExit_Fini) so their PyCData_clear() is a safe no-op. */
    CDataObject *cd = cache->owned_cdatas;
    while (cd != NULL) {
        CDataObject *next_cd = cd->b_owned_next;
        cd->b_owned_prev = NULL;
        cd->b_owned_next = NULL;
        FT_ATOMIC_STORE_PTR_RELEASE(cd->b_cache, NULL);
        cd = next_cd;
    }
    cache->owned_cdatas = NULL;

    slots = cache->slots;
    capacity = cache->capacity;
    cache->slots = NULL;
    cache->capacity = 0;
    cache->used = 0;

    tracked_mvs = cache->tracked_mvs;
    tracked_mvs_len = cache->tracked_mvs_len;
    cache->tracked_mvs = NULL;
    cache->tracked_mvs_len = 0;
    cache->tracked_mvs_cap = 0;
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);

    ctypes_inline_box_cache_destroy_unlocked(
        cache, slots, capacity, tracked_mvs, tracked_mvs_len);
}

static CDataInlineBoxCache *
ctypes_inline_box_cache_acquire(void)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    for (CDataInlineBoxCache *c = ctypes_inline_box_caches;
         c != NULL;
         c = c->next)
    {
        if (c->interp == interp) {
            c->module_refs++;
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            return c;
        }
    }
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);

    CDataInlineBoxCache *new_cache = PyMem_RawCalloc(
        1, sizeof(CDataInlineBoxCache));
    if (new_cache == NULL) {
        PyErr_NoMemory();
        return NULL;
    }
    new_cache->interp = interp;
    new_cache->module_refs = 1;
    new_cache->sweep_threshold = CDATA_INLINE_BOX_MIN_SWEEP_THRESHOLD;

    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    for (CDataInlineBoxCache *c = ctypes_inline_box_caches;
         c != NULL;
         c = c->next)
    {
        if (c->interp == interp) {
            c->module_refs++;
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            PyMem_RawFree(new_cache);
            return c;
        }
    }
    new_cache->next = ctypes_inline_box_caches;
    ctypes_inline_box_caches = new_cache;
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);

    if (PyUnstable_AtExit(interp, ctypes_inline_box_cache_atexit, new_cache) < 0) {
        /* Roll back if no other module/cdata attached to new_cache. */
        int free_now = 0;
        PyMutex_Lock(&ctypes_inline_box_caches_lock);
        assert(new_cache->module_refs > 0);
        new_cache->module_refs--;
        if (new_cache->module_refs == 0 && new_cache->owned_cdatas == NULL) {
            CDataInlineBoxCache **pp = &ctypes_inline_box_caches;
            while (*pp != NULL) {
                if (*pp == new_cache) {
                    *pp = new_cache->next;
                    break;
                }
                pp = &(*pp)->next;
            }
            new_cache->next = NULL;
            free_now = 1;
        }
        PyMutex_Unlock(&ctypes_inline_box_caches_lock);
        if (free_now) {
            PyMem_RawFree(new_cache);
        }
        return NULL;
    }

    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    new_cache->atexit_registered = 1;
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
    return new_cache;
}

static void
ctypes_inline_box_cache_release(CDataInlineBoxCache *cache)
{
    if (cache == NULL) {
        return;
    }
    int free_now = 0;
    CDataInlineBoxSlot *slots = NULL;
    size_t capacity = 0;
    PyObject **tracked_mvs = NULL;
    size_t tracked_mvs_len = 0;

    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    if (cache->module_refs > 0) {
        cache->module_refs--;
    }
    /* Normal lifetime is governed by PyUnstable_AtExit() so unloading _ctypes
     * via sys.modules.pop("_ctypes") never frees boxes still referenced by
     * live buffers / _objects.  Only free here on the rare OOM-before-atexit
     * fallback path. */
    if (!cache->atexit_registered &&
        cache->module_refs == 0 &&
        cache->owned_cdatas == NULL)
    {
        CDataInlineBoxCache **pp = &ctypes_inline_box_caches;
        while (*pp != NULL) {
            if (*pp == cache) {
                *pp = cache->next;
                break;
            }
            pp = &(*pp)->next;
        }
        cache->next = NULL;
        slots = cache->slots;
        capacity = cache->capacity;
        cache->slots = NULL;
        cache->capacity = 0;
        cache->used = 0;
        tracked_mvs = cache->tracked_mvs;
        tracked_mvs_len = cache->tracked_mvs_len;
        cache->tracked_mvs = NULL;
        cache->tracked_mvs_len = 0;
        cache->tracked_mvs_cap = 0;
        free_now = 1;
    }
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);

    if (free_now) {
        ctypes_inline_box_cache_destroy_unlocked(
            cache, slots, capacity, tracked_mvs, tracked_mvs_len);
    }
}

static inline void
ctypes_inline_box_mark_word(uintptr_t w,
                            uintptr_t min_addr, uintptr_t max_addr,
                            CDataInlineBoxSlot **addr_tab, size_t addr_mask,
                            size_t *unmarked_remaining)
{
    if (w < min_addr || w > max_addr) {
        return;
    }
    if ((w & (sizeof(void *) - 1)) != 0) {
        return;
    }
    size_t idx = ctypes_inline_box_hash_bits(w) & addr_mask;
    for (;;) {
        CDataInlineBoxSlot *s = addr_tab[idx];
        if (s == NULL) {
            return;
        }
        if ((uintptr_t)s->box == w) {
            if (!s->mark) {
                s->mark = 1;
                (*unmarked_remaining)--;
            }
            return;
        }
        idx = (idx + 1) & addr_mask;
    }
}

static void
ctypes_inline_box_scan_buffer(const char *buf, Py_ssize_t len,
                              int scan_unaligned,
                              uintptr_t min_addr, uintptr_t max_addr,
                              CDataInlineBoxSlot **addr_tab, size_t addr_mask,
                              size_t *unmarked_remaining)
{
    if (buf == NULL || len < (Py_ssize_t)sizeof(void *) ||
        *unmarked_remaining == 0)
    {
        return;
    }
    size_t ulen = (size_t)len;
    size_t step = scan_unaligned ? 1 : sizeof(void *);
    if (!scan_unaligned && (((uintptr_t)buf) & (sizeof(void *) - 1)) != 0) {
        step = 1;
    }
    size_t last = ulen - sizeof(void *);
    for (size_t off = 0; off <= last; off += step) {
        uintptr_t w;
        memcpy(&w, buf + off, sizeof(w));
        if (w >= min_addr && w <= max_addr) {
            ctypes_inline_box_mark_word(w, min_addr, max_addr,
                                        addr_tab, addr_mask,
                                        unmarked_remaining);
            if (*unmarked_remaining == 0) {
                return;
            }
        }
    }
}

/* Mark-and-sweep unreachable entries from cache.
 * Called with ctypes_inline_box_caches_lock HELD; returns with lock RELEASED
 * so evicted PyObject* boxes and pruned weakrefs are Py_DECREF'd outside lock. */
static void
ctypes_inline_box_cache_sweep_and_unlock(CDataInlineBoxCache *cache)
{
    cache->sweeping = 1;

    /* Step 0: If there are tracked from_buffer memoryview weakrefs, snapshot
     * them under lock, then resolve to live pinned PyMemoryViewObjects outside
     * the lock (never call PyWeakref_GetRef / Py_DECREF while holding lock). */
    PyObject **wr_snap = NULL;
    uint8_t *wr_dead = NULL;
    PyObject **live_mvs = NULL;
    size_t n_wr_snap = 0;
    size_t n_live_mvs = 0;
    uint64_t snap_gen = cache->tracked_mvs_gen;
    int skip_evict = 0;

    if (cache->tracked_mvs_len > 0) {
        n_wr_snap = cache->tracked_mvs_len;
        wr_snap = PyMem_RawMalloc(n_wr_snap * sizeof(PyObject *));
        wr_dead = PyMem_RawCalloc(n_wr_snap, sizeof(uint8_t));
        live_mvs = PyMem_RawMalloc(n_wr_snap * sizeof(PyObject *));
        if (wr_snap == NULL || wr_dead == NULL || live_mvs == NULL) {
            /* OOM during sweep setup: abort sweep gracefully. */
            cache->sweeping = 0;
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            PyMem_RawFree(wr_snap);
            PyMem_RawFree(wr_dead);
            PyMem_RawFree(live_mvs);
            return;
        }
        for (size_t i = 0; i < n_wr_snap; i++) {
            wr_snap[i] = Py_NewRef(cache->tracked_mvs[i]);
        }
        PyMutex_Unlock(&ctypes_inline_box_caches_lock);

        for (size_t i = 0; i < n_wr_snap; i++) {
            PyObject *mv_obj = NULL;
            int r = PyWeakref_GetRef(wr_snap[i], &mv_obj);
            if (r > 0 && mv_obj != NULL) {
                if (PyMemoryView_Check(mv_obj)) {
                    PyMemoryViewObject *mv = (PyMemoryViewObject *)mv_obj;
                    if ((mv->flags & _Py_MEMORYVIEW_RELEASED) == 0 &&
                        mv->mbuf != NULL &&
                        (mv->mbuf->flags & _Py_MANAGED_BUFFER_RELEASED) == 0 &&
                        mv->view.buf != NULL &&
                        mv->view.len >= (Py_ssize_t)sizeof(void *))
                    {
                        live_mvs[n_live_mvs++] = mv_obj;
                        continue;
                    }
                }
                Py_DECREF(mv_obj);
                wr_dead[i] = 1;
            }
            else if (r == 0) {
                wr_dead[i] = 1;
            }
            else {
                PyErr_Clear();
                skip_evict = 1;
            }
        }

        PyMutex_Lock(&ctypes_inline_box_caches_lock);
        if (cache->tracked_mvs_gen != snap_gen) {
            /* A new external buffer was registered concurrently; retry next time. */
            skip_evict = 1;
        }
    }

    PyObject **evicted = NULL;
    size_t n_evicted = 0;
    PyObject **dead_wrs = NULL;
    size_t n_dead_wrs = 0;

    if (!skip_evict && cache->used > 0 && cache->slots != NULL) {
        size_t unmarked_count = 0;
        uintptr_t min_addr = UINTPTR_MAX;
        uintptr_t max_addr = 0;

        /* Step 1 & 2: Clear mark bits, mark entries with Py_REFCNT > 1, and
         * compute tight [min_addr, max_addr] across unmarked boxes only. */
        for (size_t i = 0; i < cache->capacity; i++) {
            CDataInlineBoxSlot *s = &cache->slots[i];
            if (s->bits == 0) {
                continue;
            }
            if (Py_REFCNT(s->box) > 1) {
                s->mark = 1;
            }
            else {
                s->mark = 0;
                uintptr_t a = (uintptr_t)s->box;
                if (a < min_addr) {
                    min_addr = a;
                }
                if (a > max_addr) {
                    max_addr = a;
                }
                unmarked_count++;
            }
        }

        /* Step 3: Build O(1) open-addressed pointer hash table for unmarked
         * boxes and scan all owned_cdatas + live tracked_mvs buffers. */
        int scan_ok = 1;
        if (unmarked_count > 0) {
            size_t addr_cap = 16;
            while (addr_cap <= unmarked_count * 2) {
                if (addr_cap > SIZE_MAX / 2) {
                    scan_ok = 0;
                    break;
                }
                addr_cap *= 2;
            }
            CDataInlineBoxSlot **addr_tab = NULL;
            if (scan_ok) {
                addr_tab = PyMem_RawCalloc(addr_cap, sizeof(CDataInlineBoxSlot *));
                if (addr_tab == NULL) {
                    scan_ok = 0;
                }
            }
            if (scan_ok) {
                size_t addr_mask = addr_cap - 1;
                for (size_t i = 0; i < cache->capacity; i++) {
                    CDataInlineBoxSlot *s = &cache->slots[i];
                    if (s->bits != 0 && !s->mark) {
                        size_t idx = ctypes_inline_box_hash_bits(
                            (uintptr_t)s->box) & addr_mask;
                        while (addr_tab[idx] != NULL) {
                            idx = (idx + 1) & addr_mask;
                        }
                        addr_tab[idx] = s;
                    }
                }

                size_t remaining = unmarked_count;
                int scan_unaligned = cache->has_unaligned_store;

                for (CDataObject *cd = cache->owned_cdatas;
                     cd != NULL && remaining > 0;
                     cd = cd->b_owned_next)
                {
                    if (cd->b_ptr != NULL &&
                        cd->b_size >= (Py_ssize_t)sizeof(void *))
                    {
                        ctypes_inline_box_scan_buffer(
                            cd->b_ptr, cd->b_size, scan_unaligned,
                            min_addr, max_addr, addr_tab, addr_mask,
                            &remaining);
                    }
                }

                for (size_t i = 0; i < n_live_mvs && remaining > 0; i++) {
                    PyMemoryViewObject *mv = (PyMemoryViewObject *)live_mvs[i];
                    if ((mv->flags & _Py_MEMORYVIEW_RELEASED) == 0 &&
                        mv->mbuf != NULL &&
                        (mv->mbuf->flags & _Py_MANAGED_BUFFER_RELEASED) == 0 &&
                        mv->view.buf != NULL &&
                        mv->view.len >= (Py_ssize_t)sizeof(void *))
                    {
                        ctypes_inline_box_scan_buffer(
                            (const char *)mv->view.buf, mv->view.len,
                            scan_unaligned, min_addr, max_addr,
                            addr_tab, addr_mask, &remaining);
                    }
                }

                PyMem_RawFree(addr_tab);
            }
        }

        /* Step 4: Evict unmarked entries and right-size the hash table. */
        if (scan_ok) {
            size_t kept = 0;
            size_t to_evict = 0;
            for (size_t i = 0; i < cache->capacity; i++) {
                if (cache->slots[i].bits != 0) {
                    if (cache->slots[i].mark) {
                        kept++;
                    }
                    else {
                        to_evict++;
                    }
                }
            }

            if (to_evict > 0) {
                size_t new_cap = 16;
                while ((kept + 1) * 4 >= new_cap * 3) {
                    new_cap *= 2;
                }
                CDataInlineBoxSlot *new_slots = PyMem_RawCalloc(
                    new_cap, sizeof(CDataInlineBoxSlot));
                evicted = PyMem_RawMalloc(to_evict * sizeof(PyObject *));
                if (new_slots != NULL && evicted != NULL) {
                    size_t new_mask = new_cap - 1;
                    for (size_t i = 0; i < cache->capacity; i++) {
                        CDataInlineBoxSlot *s = &cache->slots[i];
                        if (s->bits == 0) {
                            continue;
                        }
                        if (s->mark) {
                            size_t idx = ctypes_inline_box_hash_bits(
                                s->bits) & new_mask;
                            while (new_slots[idx].bits != 0) {
                                idx = (idx + 1) & new_mask;
                            }
                            new_slots[idx].bits = s->bits;
                            new_slots[idx].box = s->box;
                            new_slots[idx].mark = 0;
                        }
                        else {
                            evicted[n_evicted++] = s->box;
                        }
                    }
                    PyMem_RawFree(cache->slots);
                    cache->slots = new_slots;
                    cache->capacity = new_cap;
                    cache->used = kept;
                }
                else {
                    PyMem_RawFree(new_slots);
                    PyMem_RawFree(evicted);
                    evicted = NULL;
                    n_evicted = 0;
                }
            }

            /* Step 5: Update sweep_threshold = max(1024, cache->used * 2). */
            size_t doubled = (cache->used <= SIZE_MAX / 2)
                ? cache->used * 2
                : SIZE_MAX;
            cache->sweep_threshold =
                (doubled > CDATA_INLINE_BOX_MIN_SWEEP_THRESHOLD)
                ? doubled
                : CDATA_INLINE_BOX_MIN_SWEEP_THRESHOLD;
        }
    }

    /* Prune dead/released memoryview weakrefs from cache->tracked_mvs. */
    if (!skip_evict && n_wr_snap > 0 && cache->tracked_mvs_len > 0) {
        size_t dead_count = 0;
        for (size_t i = 0; i < n_wr_snap; i++) {
            if (wr_dead[i]) {
                dead_count++;
            }
        }
        if (dead_count > 0) {
            dead_wrs = PyMem_RawMalloc(dead_count * sizeof(PyObject *));
            if (dead_wrs != NULL) {
                size_t write_idx = 0;
                for (size_t i = 0; i < cache->tracked_mvs_len; i++) {
                    PyObject *cur = cache->tracked_mvs[i];
                    int is_dead = 0;
                    for (size_t j = 0; j < n_wr_snap; j++) {
                        if (wr_dead[j] && wr_snap[j] == cur) {
                            is_dead = 1;
                            break;
                        }
                    }
                    if (is_dead && n_dead_wrs < dead_count) {
                        dead_wrs[n_dead_wrs++] = cur;
                    }
                    else {
                        cache->tracked_mvs[write_idx++] = cur;
                    }
                }
                cache->tracked_mvs_len = write_idx;
                if (write_idx == 0) {
                    PyMem_RawFree(cache->tracked_mvs);
                    cache->tracked_mvs = NULL;
                    cache->tracked_mvs_cap = 0;
                }
            }
        }
    }

    cache->sweeping = 0;
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);

    /* Release all Python references outside the lock. */
    for (size_t i = 0; i < n_evicted; i++) {
        Py_DECREF(evicted[i]);
    }
    PyMem_RawFree(evicted);

    for (size_t i = 0; i < n_live_mvs; i++) {
        Py_DECREF(live_mvs[i]);
    }
    PyMem_RawFree(live_mvs);

    for (size_t i = 0; i < n_wr_snap; i++) {
        Py_DECREF(wr_snap[i]);
    }
    PyMem_RawFree(wr_snap);
    PyMem_RawFree(wr_dead);

    for (size_t i = 0; i < n_dead_wrs; i++) {
        Py_DECREF(dead_wrs[i]);
    }
    PyMem_RawFree(dead_wrs);
}

static CDataInlineBoxCache *
ctypes_inline_box_cache_find_locked(PyInterpreterState *interp)
{
    for (CDataInlineBoxCache *c = ctypes_inline_box_caches;
         c != NULL;
         c = c->next)
    {
        if (c->interp == interp) {
            return c;
        }
    }
    return NULL;
}

PyObject *
_ctypes_intern_inline_box(PyValueBorrow val, PyObject *candidate)
{
    uintptr_t bits = val.bits;
    assert(bits != 0 && PyValue_IsInline(val));
    PyInterpreterState *interp = _PyInterpreterState_GET();
    size_t h = ctypes_inline_box_hash_bits(bits);

    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    CDataInlineBoxCache *cache = ctypes_inline_box_cache_find_locked(interp);
    if (cache == NULL) {
        PyMutex_Unlock(&ctypes_inline_box_caches_lock);
        return Py_NewRef(candidate);
    }

    if (cache->capacity > 0) {
        size_t mask = cache->capacity - 1;
        size_t idx = h & mask;
        for (;;) {
            CDataInlineBoxSlot *s = &cache->slots[idx];
            if (s->bits == 0) {
                break;
            }
            if (s->bits == bits) {
                PyObject *res = Py_NewRef(s->box);
                PyMutex_Unlock(&ctypes_inline_box_caches_lock);
                return res;
            }
            idx = (idx + 1) & mask;
        }
    }

    if (cache->used >= cache->sweep_threshold && !cache->sweeping) {
        ctypes_inline_box_cache_sweep_and_unlock(cache);

        /* Re-acquire and re-check after unlocking for Py_DECREF. */
        PyMutex_Lock(&ctypes_inline_box_caches_lock);
        cache = ctypes_inline_box_cache_find_locked(interp);
        if (cache == NULL) {
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            return Py_NewRef(candidate);
        }
        if (cache->capacity > 0) {
            size_t mask = cache->capacity - 1;
            size_t idx = h & mask;
            for (;;) {
                CDataInlineBoxSlot *s = &cache->slots[idx];
                if (s->bits == 0) {
                    break;
                }
                if (s->bits == bits) {
                    PyObject *res = Py_NewRef(s->box);
                    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
                    return res;
                }
                idx = (idx + 1) & mask;
            }
        }
    }

    if (cache->capacity == 0 || (cache->used + 1) * 4 >= cache->capacity * 3) {
        size_t new_cap = (cache->capacity == 0) ? 16 : cache->capacity * 2;
        CDataInlineBoxSlot *new_slots = PyMem_RawCalloc(
            new_cap, sizeof(CDataInlineBoxSlot));
        if (new_slots == NULL) {
            PyMutex_Unlock(&ctypes_inline_box_caches_lock);
            PyErr_NoMemory();
            return NULL;
        }
        size_t new_mask = new_cap - 1;
        for (size_t i = 0; i < cache->capacity; i++) {
            uintptr_t obits = cache->slots[i].bits;
            if (obits != 0) {
                size_t idx = ctypes_inline_box_hash_bits(obits) & new_mask;
                while (new_slots[idx].bits != 0) {
                    idx = (idx + 1) & new_mask;
                }
                new_slots[idx].bits = obits;
                new_slots[idx].box = cache->slots[i].box;
                new_slots[idx].mark = 0;
            }
        }
        PyMem_RawFree(cache->slots);
        cache->slots = new_slots;
        cache->capacity = new_cap;
    }

    size_t mask = cache->capacity - 1;
    size_t idx = h & mask;
    while (cache->slots[idx].bits != 0) {
        idx = (idx + 1) & mask;
    }
    cache->slots[idx].bits = bits;
    cache->slots[idx].box = Py_NewRef(candidate);
    cache->slots[idx].mark = 0;
    cache->used++;
    PyObject *res = Py_NewRef(candidate);
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
    return res;
}

static int
ctypes_dict_trace_traverse(PyObject *op, visitproc visit, void *arg)
{
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (op != interp->sysdict) {
        return 0;
    }
    int err = 0;
    PyMutex_Lock(&ctypes_inline_box_caches_lock);
    CDataInlineBoxCache *cache = ctypes_inline_box_cache_find_locked(interp);
    if (cache != NULL) {
        if (cache->slots != NULL) {
            for (size_t i = 0; i < cache->capacity; i++) {
                if (cache->slots[i].bits != 0 && cache->slots[i].box != NULL) {
                    err = visit(cache->slots[i].box, arg);
                    if (err != 0) {
                        break;
                    }
                }
            }
        }
        if (err == 0 && cache->tracked_mvs != NULL) {
            for (size_t i = 0; i < cache->tracked_mvs_len; i++) {
                if (cache->tracked_mvs[i] != NULL) {
                    err = visit(cache->tracked_mvs[i], arg);
                    if (err != 0) {
                        break;
                    }
                }
            }
        }
    }
    PyMutex_Unlock(&ctypes_inline_box_caches_lock);
    return err;
}

/* Compute the byte-range intersection of range A (root1, addr1, size1) and
 * range B (root2, addr2, size2), expressed as relative byte offsets
 * [*out_rel_start, *out_rel_end) within range B [0, size2).
 * Returns 1 if the ranges overlap (rel_start < rel_end), 0 otherwise. */
static inline int
keepref_loc_intersect(CDataObject *root1, uintptr_t addr1, size_t size1,
                      CDataObject *root2, uintptr_t addr2, size_t size2,
                      size_t *out_rel_start, size_t *out_rel_end)
{
    if (size1 == 0 || size2 == 0) {
        return 0;
    }
    uintptr_t a1, a2;
    if (root1 == root2) {
        if (root1 == NULL && (addr1 == 0 || addr2 == 0)) {
            return 0;
        }
        a1 = addr1;
        a2 = addr2;
    }
    else if (root1 != NULL && root2 == NULL) {
        if (addr2 == 0 || root1->b_ptr == NULL || root1->b_size <= 0) {
            return 0;
        }
        uintptr_t span1 = (uintptr_t)root1->b_size;
        if (addr1 > span1 || size1 > span1 - addr1) {
            return 0;
        }
        a1 = (uintptr_t)root1->b_ptr + addr1;
        a2 = addr2;
    }
    else if (root1 == NULL && root2 != NULL) {
        if (addr1 == 0 || root2->b_ptr == NULL || root2->b_size <= 0) {
            return 0;
        }
        uintptr_t span2 = (uintptr_t)root2->b_size;
        if (addr2 > span2 || size2 > span2 - addr2) {
            return 0;
        }
        a1 = addr1;
        a2 = (uintptr_t)root2->b_ptr + addr2;
    }
    else {
        /* Distinct owned CDataObject allocations cannot overlap. */
        return 0;
    }

    size_t rel_start, rel_end;
    if (a1 >= a2) {
        uintptr_t diff = a1 - a2;
        if (diff >= size2) {
            return 0;
        }
        rel_start = (size_t)diff;
        size_t rem_b = size2 - rel_start;
        rel_end = rel_start + (size1 < rem_b ? size1 : rem_b);
    }
    else {
        uintptr_t diff = a2 - a1;
        if (diff >= size1) {
            return 0;
        }
        rel_start = 0;
        size_t rem_a = size1 - (size_t)diff;
        rel_end = (rem_a < size2) ? rem_a : size2;
    }
    if (out_rel_start != NULL) {
        *out_rel_start = rel_start;
    }
    if (out_rel_end != NULL) {
        *out_rel_end = rel_end;
    }
    return 1;
}

static inline void
keepref_frame_push(KeepRefStack *stack, KeepRefFrame *frame,
                   PyObject *b_objects, const char *key, size_t key_len,
                   CDataObject *loc_root, uintptr_t loc_addr, size_t loc_size)
{
    frame->tstate = _PyThreadState_GET();
    frame->b_objects = b_objects;
    frame->key = key;
    frame->key_len = key_len;
    frame->loc_root = loc_root;
    frame->loc_addr = loc_addr;
    frame->loc_size = loc_size;
    frame->stored = 0;
    frame->loc_superseded = 0;
    PyMutex_Lock(&stack->lock);
    frame->prev = stack->active_frames;
    FT_ATOMIC_STORE_PTR_RELEASE(stack->active_frames, frame);
    PyMutex_Unlock(&stack->lock);
}

static inline void
keepref_frame_mark_enclosing(KeepRefStack *stack, KeepRefFrame *self_frame,
                             PyObject *b_objects,
                             const char *key, size_t key_len,
                             CDataObject *loc_root, uintptr_t loc_addr,
                             size_t loc_size)
{
    if (b_objects == NULL && loc_root == NULL && loc_addr == 0) {
        return;
    }
    if (self_frame != NULL &&
        FT_ATOMIC_LOAD_PTR_ACQUIRE(self_frame->prev) == NULL)
    {
        return;
    }
    PyMutex_Lock(&stack->lock);
    KeepRefFrame *start = (self_frame != NULL)
        ? self_frame->prev
        : stack->active_frames;
    for (KeepRefFrame *f = start; f != NULL; f = f->prev) {
        size_t rs = 0, re = 0;
        int overlaps = keepref_loc_intersect(
            loc_root, loc_addr, loc_size,
            f->loc_root, f->loc_addr, f->loc_size, &rs, &re);
        if (overlaps) {
            f->loc_superseded = 1;
            if (b_objects != NULL && key != NULL &&
                f->b_objects == b_objects &&
                f->key_len == key_len &&
                memcmp(f->key, key, key_len) == 0 &&
                FT_ATOMIC_LOAD_INT(f->stored) <= 0 &&
                rs == 0 && re == f->loc_size)
            {
                FT_ATOMIC_STORE_INT(f->stored, -1);
            }
        }
    }
    PyMutex_Unlock(&stack->lock);
}

void
_ctypes_keepref_mark_raw_write(ctypes_state *st, const void *addr, size_t size)
{
    if (addr == NULL || size == 0) {
        return;
    }
    if (Py_UNLIKELY(FT_ATOMIC_LOAD_PTR_ACQUIRE(st->keepref_stack.active_frames) != NULL)) {
        keepref_frame_mark_enclosing(
            &st->keepref_stack, NULL, NULL, NULL, 0,
            NULL, (uintptr_t)addr, size);
    }
}

static inline void
keepref_frame_pop(KeepRefStack *stack, KeepRefFrame *frame,
                  int *out_loc_superseded)
{
    PyMutex_Lock(&stack->lock);
    KeepRefFrame **pp = &stack->active_frames;
    while (*pp != NULL && *pp != frame) {
        pp = &(*pp)->prev;
    }
    if (*pp == frame) {
        if (pp == &stack->active_frames) {
            FT_ATOMIC_STORE_PTR_RELEASE(stack->active_frames, frame->prev);
        }
        else {
            *pp = frame->prev;
        }
    }
    frame->prev = NULL;
    int loc_sup = frame->loc_superseded;
    PyMutex_Unlock(&stack->lock);
    if (out_loc_superseded != NULL) {
        *out_loc_superseded = loc_sup;
    }
}

static CDataObject *
PyCData_GetContainer(CDataObject *self)
{
    while (self->b_base) {
        self = self->b_base;
    }
    CDataObject *res = self;
    Py_BEGIN_CRITICAL_SECTION(self);
    // avoid using return directly in this block because critical section
    // needs to be released before returning
    if (self->b_objects == NULL) {
        if (self->b_length) {
            self->b_objects = PyDict_New();
            if (self->b_objects == NULL) {
                res = NULL;
                goto exit;
            }
        } else {
            self->b_objects = Py_NewRef(Py_None);
        }
    }
exit:;
    Py_END_CRITICAL_SECTION();
    return res;
}

static PyObject *
GetKeepedObjects(CDataObject *target)
{
    CDataObject *container;
    container = PyCData_GetContainer(target);
    if (container == NULL)
        return NULL;
    return container->b_objects;
}

static PyObject *
unique_key(CDataObject *target, Py_ssize_t index)
{
    char string[256];
    char *cp = string;
    size_t bytes_left;

    Py_BUILD_ASSERT(sizeof(string) - 1 > sizeof(Py_ssize_t) * 2);
    cp += sprintf(cp, "%x", Py_SAFE_DOWNCAST(index, Py_ssize_t, int));
    while (target->b_base) {
        bytes_left = sizeof(string) - (cp - string) - 1;
        /* Hex format needs 2 characters per byte */
        if (bytes_left < sizeof(Py_ssize_t) * 2) {
            PyErr_SetString(PyExc_ValueError,
                            "ctypes object structure too deep");
            return NULL;
        }
        cp += sprintf(cp, ":%x", Py_SAFE_DOWNCAST(target->b_index, Py_ssize_t, int));
        target = target->b_base;
    }
    return PyUnicode_FromStringAndSize(string, cp-string);
}

typedef struct {
    PyObject *old_obj;
    PyValue old_entry;
    int superseded;
    int callback_may_have_run;
    uint64_t pre_gen;
    int has_pre_owner;
    uintptr_t pre_owner_addr;
    uint64_t pre_owner_gen;
    const void *pre_mv_mbuf;
    const void *pre_mv_obj;
} KeepRefDeferred;

static inline void
KeepRefDeferred_Release(KeepRefDeferred *d)
{
    Py_CLEAR(d->old_obj);
    PyValue_XCLOSE(d->old_entry);
    d->old_entry = PyValue_NULL;
    d->superseded = 0;
    d->callback_may_have_run = 0;
    d->pre_gen = 0;
    d->has_pre_owner = 0;
    d->pre_owner_addr = 0;
    d->pre_owner_gen = 0;
    d->pre_mv_mbuf = NULL;
    d->pre_mv_obj = NULL;
}

static int
KeepRef_lock_held(CDataObject *target, Py_ssize_t index, PyObject *keep,
                  KeepRefDeferred *deferred,
                  CDataObject *loc_root, uintptr_t loc_addr, size_t loc_size)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(target);
    int result;
    CDataObject *ob;
    PyObject *key;

/* Optimization: no need to store None */
    if (keep == Py_None) {
        ctypes_state *st = get_module_state_by_def(Py_TYPE(target));
        if ((loc_root != NULL || loc_addr != 0) && loc_size > 0 &&
            Py_UNLIKELY(FT_ATOMIC_LOAD_PTR_ACQUIRE(st->keepref_stack.active_frames) != NULL))
        {
            PyObject *b_objs = NULL;
            const char *kstr = NULL;
            Py_ssize_t klen = 0;
            key = NULL;
            ob = PyCData_GetContainer(target);
            if (ob != NULL && ob->b_objects != NULL &&
                PyDict_CheckExact(ob->b_objects))
            {
                key = unique_key(target, index);
                if (key != NULL) {
                    kstr = PyUnicode_AsUTF8AndSize(key, &klen);
                    if (kstr != NULL) {
                        b_objs = ob->b_objects;
                    }
                    else {
                        PyErr_Clear();
                    }
                }
                else {
                    PyErr_Clear();
                }
            }
            else if (ob == NULL) {
                PyErr_Clear();
            }
            keepref_frame_mark_enclosing(
                &st->keepref_stack, NULL, b_objs,
                kstr, (size_t)klen, loc_root, loc_addr, loc_size);
            Py_XDECREF(key);
        }
        Py_DECREF(Py_None);
        return 0;
    }
    ob = PyCData_GetContainer(target);
    if (ob == NULL) {
        Py_DECREF(keep);
        return -1;
    }
    if (ob->b_objects == NULL || !PyDict_CheckExact(ob->b_objects)) {
        PyObject *old_obj = ob->b_objects;
        ob->b_objects = keep; /* refcount consumed */
        ctypes_state *st = get_module_state_by_def(Py_TYPE(ob));
        if ((loc_root != NULL || loc_addr != 0) && loc_size > 0 &&
            Py_UNLIKELY(FT_ATOMIC_LOAD_PTR_ACQUIRE(st->keepref_stack.active_frames) != NULL))
        {
            keepref_frame_mark_enclosing(
                &st->keepref_stack, NULL, NULL, NULL, 0,
                loc_root, loc_addr, loc_size);
        }
        if (deferred != NULL) {
            deferred->old_obj = old_obj;
        }
        else {
            Py_XDECREF(old_obj);
        }
        return 0;
    }
    key = unique_key(target, index);
    if (key == NULL) {
        Py_DECREF(keep);
        return -1;
    }
    Py_ssize_t klen = 0;
    const char *kstr = PyUnicode_AsUTF8AndSize(key, &klen);
    if (kstr == NULL) {
        Py_DECREF(key);
        Py_DECREF(keep);
        return -1;
    }
    ctypes_state *st = get_module_state_by_def(Py_TYPE(ob));
    /* Hold a strong reference to b_objects across the dict store so it cannot
     * be deallocated while the KeepRefFrame references it. */
    PyObject *b_objects = Py_NewRef(ob->b_objects);
    PyValueBorrow keep_v = PyValue_FromObjectBorrow(keep);
    PyValueBorrow key_v = PyValue_FromObjectBorrow(key);
    PyValue displaced = PyValue_NULL;
    PyDictObject *mp = (PyDictObject *)b_objects;
    int cb_possible = (!DK_IS_UNICODE(mp->ma_keys) ||
                       mp->ma_values != NULL ||
                       (mp->_ma_watcher_tag & DICT_WATCHER_MASK) != 0);
    if (deferred != NULL && cb_possible && loc_root == NULL &&
        loc_addr != 0 && loc_size > 0)
    {
        /* Snapshot the exact pre-callback owner identity and buffer generation
         * (without extending owner lifetime) so post-callback rollback cannot
         * be fooled by address reuse (ABA). */
        deferred->pre_gen = FT_ATOMIC_LOAD_UINT64_ACQUIRE(st->cdata_gen);
        deferred->has_pre_owner = 1;
        PyObject *pre_owner = cdata_find_buffer_owner(
            st, b_objects, (const char *)loc_addr, (Py_ssize_t)loc_size,
            0, 0, 0, NULL, NULL);
        if (pre_owner != NULL) {
            deferred->pre_owner_addr = (uintptr_t)pre_owner;
            if (CDataObject_Check(st, pre_owner)) {
                deferred->pre_owner_gen = ((CDataObject *)pre_owner)->b_gen;
            }
            else if (PyMemoryView_Check(pre_owner)) {
                PyMemoryViewObject *mv = (PyMemoryViewObject *)pre_owner;
                deferred->pre_mv_mbuf = (const void *)mv->mbuf;
                deferred->pre_mv_obj = (const void *)mv->view.obj;
            }
            Py_DECREF(pre_owner);
        }
    }
    KeepRefFrame frame;
    keepref_frame_push(&st->keepref_stack, &frame, b_objects,
                       kstr, (size_t)klen, loc_root, loc_addr, loc_size);
    result = _PyDict_SetValueReportStore(
        b_objects, key_v, keep_v, &frame.stored,
        deferred != NULL ? &displaced : NULL);
    int loc_superseded = 0;
    if (result == 0) {
        int did_store = (FT_ATOMIC_LOAD_INT(frame.stored) > 0);
        if (did_store) {
            keepref_frame_mark_enclosing(&st->keepref_stack, &frame,
                                         b_objects, kstr, (size_t)klen,
                                         loc_root, loc_addr, loc_size);
        }
        keepref_frame_pop(&st->keepref_stack, &frame, &loc_superseded);
        if (deferred != NULL) {
            deferred->old_entry = displaced;
            deferred->superseded = (!did_store || loc_superseded);
        }
        else {
            PyValue_XCLOSE(displaced);
        }
    }
    else {
        keepref_frame_pop(&st->keepref_stack, &frame, &loc_superseded);
        if (deferred != NULL) {
            deferred->superseded = loc_superseded;
            deferred->callback_may_have_run = cb_possible;
        }
        PyValue_XCLOSE(displaced);
    }
    Py_DECREF(b_objects);
    Py_DECREF(key);
    Py_DECREF(keep);
    return result;
}

/*
 * Keep a reference to 'keep' in the 'target', at index 'index'.
 *
 * If 'keep' is None, do nothing.
 *
 * Otherwise create a dictionary (if it does not yet exist) id the root
 * objects 'b_objects' item, which will store the 'keep' object under a unique
 * key.
 *
 * The unique_key helper travels the target's b_base pointer down to the root,
 * building a string containing hex-formatted indexes found during traversal,
 * separated by colons.
 *
 * The index tuple is used as a key into the root object's b_objects dict.
 *
 * Note: This function steals a refcount of the third argument, even if it
 * fails!
 */
static int
KeepRef_defer_loc(CDataObject *target, Py_ssize_t index, PyObject *keep,
                  KeepRefDeferred *deferred,
                  CDataObject *loc_root, uintptr_t loc_addr, size_t loc_size)
{
    deferred->old_obj = NULL;
    deferred->old_entry = PyValue_NULL;
    deferred->superseded = 0;
    deferred->callback_may_have_run = 0;
    deferred->pre_gen = 0;
    deferred->has_pre_owner = 0;
    deferred->pre_owner_addr = 0;
    deferred->pre_owner_gen = 0;
    deferred->pre_mv_mbuf = NULL;
    deferred->pre_mv_obj = NULL;
    int res;
    Py_BEGIN_CRITICAL_SECTION(target);
    res = KeepRef_lock_held(target, index, keep, deferred,
                            loc_root, loc_addr, loc_size);
    Py_END_CRITICAL_SECTION();
    return res;
}

static int
KeepRef(CDataObject *target, Py_ssize_t index, PyObject *keep)
{
    int res;
    Py_BEGIN_CRITICAL_SECTION(target);
    res = KeepRef_lock_held(target, index, keep, NULL, NULL, 0, 0);
    Py_END_CRITICAL_SECTION();
    return res;
}

/******************************************************************/
/*
  PyCData_Type
 */

/*[clinic input]
class _ctypes.PyCData "PyObject *" "clinic_state()->PyCData_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=ac13df38dee3c22c]*/


static int
PyCData_traverse(PyObject *op, visitproc visit, void *arg)
{
    CDataObject *self = _CDataObject_CAST(op);
    Py_VISIT(self->b_objects);
    Py_VISIT((PyObject *)self->b_base);
    PyTypeObject *type = Py_TYPE(self);
    Py_VISIT(type);
    return 0;
}

static int
PyCData_clear(PyObject *op)
{
    CDataObject *self = _CDataObject_CAST(op);
    ctypes_inline_box_cache_unlink_cdata(self);
    Py_CLEAR(self->b_objects);
    if ((self->b_needsfree)
        && _CDataObject_HasExternalBuffer(self))
        PyMem_Free(self->b_ptr);
    self->b_ptr = NULL;
    Py_CLEAR(self->b_base);
    return 0;
}

static void
PyCData_dealloc(PyObject *self)
{
    PyTypeObject *type = Py_TYPE(self);
    PyObject_GC_UnTrack(self);
    (void)PyCData_clear(self);
    type->tp_free(self);
    Py_DECREF(type);
}

static PyMemberDef PyCData_members[] = {
    { "_b_base_", _Py_T_OBJECT,
      offsetof(CDataObject, b_base), Py_READONLY,
      "the base object" },
    { "_b_needsfree_", Py_T_INT,
      offsetof(CDataObject, b_needsfree), Py_READONLY,
      "whether the object owns the memory or not" },
    { "_objects", _Py_T_OBJECT,
      offsetof(CDataObject, b_objects), Py_READONLY,
      "internal objects tree (NEVER CHANGE THIS OBJECT!)"},
    { NULL },
};

/* Find the innermost type of an array type, returning a borrowed reference */
static PyObject *
PyCData_item_type(ctypes_state *st, PyObject *type)
{
    if (PyCArrayTypeObject_Check(st, type)) {
        PyObject *elem_type;

        /* asserts used here as these are all guaranteed by construction */
        StgInfo *stg_info;
        if (PyStgInfo_FromType(st, type, &stg_info) < 0) {
            return NULL;
        }
        assert(stg_info);
        elem_type = stg_info->proto;
        assert(elem_type);
        return PyCData_item_type(st, elem_type);
    }
    else {
        return type;
    }
}

static int
PyCData_NewGetBuffer(PyObject *myself, Py_buffer *view, int flags)
{
    CDataObject *self = _CDataObject_CAST(myself);

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(myself)));
    StgInfo *info;
    if (PyStgInfo_FromObject(st, myself, &info) < 0) {
        return -1;
    }
    assert(info);

    PyObject *item_type = PyCData_item_type(st, (PyObject*)Py_TYPE(myself));
    if (item_type == NULL) {
        return 0;
    }

    if (view == NULL) return 0;

    StgInfo *item_info;
    if (PyStgInfo_FromType(st, item_type, &item_info) < 0) {
        return -1;
    }
    assert(item_info);

    view->buf = self->b_ptr;
    view->obj = Py_NewRef(myself);
    view->len = self->b_size;
    view->readonly = 0;
    /* use default format character if not set */
    view->format = info->format ? info->format : "B";
    view->ndim = info->ndim;
    view->shape = info->shape;
    view->itemsize = item_info->size;
    view->strides = NULL;
    view->suboffsets = NULL;
    view->internal = NULL;
    return 0;
}

/*[clinic input]
@critical_section
_ctypes.PyCData.__reduce__

    myself: self
    cls: defining_class
    /
[clinic start generated code]*/

static PyValue
_ctypes_PyCData___reduce___impl(PyObject *myself, PyTypeObject *cls)
/*[clinic end generated code: output=1bad502dfaf9bd65 input=6a464e1a1e2bbdbd]*/
{
    CDataObject *self = _CDataObject_CAST(myself);

    ctypes_state *st = get_module_state_by_class(cls);
    StgInfo *info;
    if (PyStgInfo_FromObject(st, myself, &info) < 0) {
        return PyValue_NULL;
    }
    assert(info);

    if (info->flags & (TYPEFLAG_ISPOINTER|TYPEFLAG_HASPOINTER)) {
        PyErr_SetString(PyExc_ValueError,
                        "ctypes objects containing pointers cannot be pickled");
        return PyValue_NULL;
    }
    PyObject *dict = PyObject_GetAttrString(myself, "__dict__");
    if (dict == NULL) {
        return PyValue_NULL;
    }
    PyObject *bytes;
    bytes = PyBytes_FromStringAndSize(self->b_ptr, self->b_size);
    return _PyValue_FromObjectResult(Py_BuildValue("O(O(NN))", st->_unpickle, Py_TYPE(myself), dict,
                         bytes));
}

/*[clinic input]
@critical_section
_ctypes.PyCData.__setstate__

    myself: self
    dict: object(subclass_of="&PyDict_Type")
    data: str(accept={str, robuffer}, zeroes=True)
    /
[clinic start generated code]*/

static PyObject *
_ctypes_PyCData___setstate___impl(PyObject *myself, PyObject *dict,
                                  const char *data, Py_ssize_t data_length)
/*[clinic end generated code: output=8bd4c0a5b4f254bd input=124f5070258254c6]*/
{
    CDataObject *self = _CDataObject_CAST(myself);

    if (data_length > self->b_size) {
        data_length = self->b_size;
    }
    memmove(self->b_ptr, data, data_length);
    if (data_length > 0) {
        ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
        keepref_frame_mark_direct_write(st, self, self->b_ptr, data_length);
    }
    PyObject *mydict = PyObject_GetAttrString(myself, "__dict__");
    if (mydict == NULL) {
        return NULL;
    }
    if (!PyDict_Check(mydict)) {
        PyErr_Format(PyExc_TypeError,
                     "%.200s.__dict__ must be a dictionary, not %.200s",
                     Py_TYPE(myself)->tp_name, Py_TYPE(mydict)->tp_name);
        Py_DECREF(mydict);
        return NULL;
    }
    int res = PyDict_Update(mydict, dict);
    Py_DECREF(mydict);
    if (res == -1)
        return NULL;
    Py_RETURN_NONE;
}

/*[clinic input]
_ctypes.PyCData.__ctypes_from_outparam__

default __ctypes_from_outparam__ method returns self.
[clinic start generated code]*/

static PyValue
_ctypes_PyCData___ctypes_from_outparam___impl(PyObject *self)
/*[clinic end generated code: output=ade3e8041469c6be input=910c5fec33e268c9]*/
{
    return PyValue_DUP(PyValue_FromObjectBorrow(self));
}

static PyMethodDef PyCData_methods[] = {
    _CTYPES_PYCDATA___CTYPES_FROM_OUTPARAM___METHODDEF
    _CTYPES_PYCDATA___SETSTATE___METHODDEF
    _CTYPES_PYCDATA___REDUCE___METHODDEF
    { NULL, NULL },
};

/*
 * CData objects are mutable, so they cannot be hashable. Setting tp_hash to
 * PyObject_HashNotImplemented() makes type_ready() set __hash__ to None.
 *
 * Unfortunately, on Windows, PyObject_HashNotImplemented is imported from
 * the Python DLL. MSVC resolves imported functions in static initializers to
 * local thunks, and Clang does the same even for local aggregate initializers.
 * Assign the hash slot explicitly at runtime to load the real address from
 * the import table.
 */
static PyObject *
PyCData_create_type(PyObject *mod)
{
    PyType_Slot slots[] = {
        {Py_tp_dealloc, PyCData_dealloc},
        {Py_tp_hash, NULL},
        {Py_tp_doc, PyDoc_STR("The common base class of all ctypes "
                              "data types.")},
        {Py_tp_traverse, PyCData_traverse},
        {Py_tp_clear, PyCData_clear},
        {Py_tp_methods, PyCData_methods},
        {Py_tp_members, PyCData_members},
        {Py_bf_getbuffer, PyCData_NewGetBuffer},
        {0, NULL},
    };
    slots[1].pfunc = PyObject_HashNotImplemented;
    PyType_Spec spec = {
        .name = "_ctypes._CData",
        .basicsize = sizeof(CDataObject),
        .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
                  Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_IMMUTABLETYPE |
                  Py_TPFLAGS_DISALLOW_INSTANTIATION),
        .slots = slots,
    };
    return PyType_FromMetaclass(NULL, mod, &spec, NULL);
}

static int
PyCData_MallocBuffer(ctypes_state *st, CDataObject *obj, StgInfo *info)
{
    /* We don't have to lock in this function, because it's only
     * used in constructors and therefore does not have concurrent
     * access.
     */
   assert (Py_REFCNT(obj) == 1);
   assert(stginfo_get_dict_final(info) == 1);

    if ((size_t)info->size <= sizeof(obj->b_value)) {
        /* No need to call malloc, can use the default buffer */
        obj->b_ptr = (char *)&obj->b_value;
        /* The b_needsfree flag does not mean that we actually did
           call PyMem_Malloc to allocate the memory block; instead it
           means we are the *owner* of the memory and are responsible
           for freeing resources associated with the memory.  This is
           also the reason that b_needsfree is exposed to Python.
         */
        obj->b_needsfree = 1;
    } else {
        /* In python 2.4, and ctypes 0.9.6, the malloc call took about
           33% of the creation time for c_int().
        */
        obj->b_ptr = (char *)PyMem_Malloc(info->size);
        if (obj->b_ptr == NULL) {
            PyErr_NoMemory();
            return -1;
        }
        obj->b_needsfree = 1;
        memset(obj->b_ptr, 0, info->size);
    }
    obj->b_size = info->size;
    obj->b_gen = cdata_next_gen(st);
    ctypes_inline_box_cache_link_cdata(st->inline_box_cache, obj);
    return 0;
}

PyObject *
PyCData_FromBaseObj(ctypes_state *st,
                    PyObject *type, PyObject *base, Py_ssize_t index, char *adr)
{
    CDataObject *cmem;

    assert(PyType_Check(type));

    StgInfo *info;
    if (PyStgInfo_FromType(st, type, &info) < 0) {
        return NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return NULL;
    }

    stginfo_set_dict_final(info);
    cmem = (CDataObject *)((PyTypeObject *)type)->tp_alloc((PyTypeObject *)type, 0);
    if (cmem == NULL) {
        return NULL;
    }
    assert(CDataObject_Check(st, cmem));
    cmem->b_length = info->length;
    cmem->b_size = info->size;
    if (base) { /* use base's buffer */
        assert(CDataObject_Check(st, base));
        cmem->b_ptr = adr;
        cmem->b_needsfree = 0;
        cmem->b_base = (CDataObject *)Py_NewRef(base);
        cmem->b_index = index;
    } else { /* copy contents of adr */
        if (-1 == PyCData_MallocBuffer(st, cmem, info)) {
            Py_DECREF(cmem);
            return NULL;
        }
        memcpy(cmem->b_ptr, adr, info->size);
        cmem->b_index = index;
    }
    return (PyObject *)cmem;
}

/*
 Box a memory block into a CData instance.
*/
PyObject *
PyCData_AtAddress(ctypes_state *st, PyObject *type, void *buf)
{
    CDataObject *pd;

    if (PySys_Audit("ctypes.cdata", "n", (Py_ssize_t)buf) < 0) {
        return NULL;
    }

    assert(PyType_Check(type));

    StgInfo *info;
    if (PyStgInfo_FromType(st, type, &info) < 0) {
        return NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return NULL;
    }

    stginfo_set_dict_final(info);

    pd = (CDataObject *)((PyTypeObject *)type)->tp_alloc((PyTypeObject *)type, 0);
    if (!pd) {
        return NULL;
    }
    assert(CDataObject_Check(st, pd));
    pd->b_ptr = (char *)buf;
    pd->b_length = info->length;
    pd->b_size = info->size;
    return (PyObject *)pd;
}

/*
  This function returns TRUE for c_int, c_void_p, and these kind of
  classes.  FALSE otherwise FALSE also for subclasses of c_int and
  such.
*/
int _ctypes_simple_instance(ctypes_state *st, PyObject *obj)
{
    PyTypeObject *type = (PyTypeObject *)obj;

    if (PyCSimpleTypeObject_Check(st, type)) {
        return type->tp_base != st->Simple_Type;
    }
    return 0;
}

PyObject *
PyCData_get(ctypes_state *st, PyObject *type, GETFUNC getfunc, PyObject *src,
          Py_ssize_t index, Py_ssize_t size, char *adr)
{
    if (getfunc) {
        PyObject *res;
        Py_BEGIN_CRITICAL_SECTION(src);
        res = getfunc(adr, size);
        Py_END_CRITICAL_SECTION();
        return res;
    }
    assert(type);
    StgInfo *info;
    if (PyStgInfo_FromType(st, type, &info) < 0) {
        return NULL;
    }
    if (info && info->getfunc && !_ctypes_simple_instance(st, type)) {
        PyObject *res;
        Py_BEGIN_CRITICAL_SECTION(src);
        res = info->getfunc(adr, size);
        Py_END_CRITICAL_SECTION();
        return res;
    }
    return PyCData_FromBaseObj(st, type, src, index, adr);
}

/* Lightweight owned-buffer anchor: tracks (root, offset) ONLY when ptr lies
 * inside root's own resizable buffer (root->b_needsfree && root->b_base == NULL).
 * For external targets (Pointer dereferences, subobjects of Pointers,
 * from_buffer, from_address), root is NULL. */
typedef struct {
    CDataObject *root;
    Py_ssize_t offset;
} CDataOwnedAnchor;

static inline CDataObject *
cdata_get_root(CDataObject *obj)
{
    if (obj == NULL) {
        return NULL;
    }
    while (obj->b_base != NULL) {
        obj = obj->b_base;
    }
    return obj;
}

static inline CDataOwnedAnchor
cdata_owned_anchor_capture(CDataObject *obj, const char *ptr,
                           Py_ssize_t write_size)
{
    CDataOwnedAnchor anchor = {NULL, 0};
    if (obj == NULL || ptr == NULL || write_size < 0) {
        return anchor;
    }
    CDataObject *root = cdata_get_root(obj);
    if (root->b_needsfree && root->b_ptr != NULL && root->b_size > 0) {
        uintptr_t base = (uintptr_t)root->b_ptr;
        uintptr_t addr = (uintptr_t)ptr;
        uintptr_t span = (uintptr_t)root->b_size;
        if (addr >= base &&
            (addr - base) <= span &&
            (uintptr_t)write_size <= span - (addr - base))
        {
            anchor.root = root;
            anchor.offset = (Py_ssize_t)(addr - base);
        }
    }
    return anchor;
}

static inline char *
cdata_owned_anchor_resolve(const CDataOwnedAnchor *anchor, Py_ssize_t write_size)
{
    CDataObject *root = anchor->root;
    if (root != NULL &&
        root->b_ptr != NULL &&
        anchor->offset >= 0 &&
        write_size >= 0 &&
        anchor->offset <= root->b_size &&
        write_size <= root->b_size - anchor->offset)
    {
        return root->b_ptr + anchor->offset;
    }
    return NULL;
}

static void
keepref_frame_mark_direct_write(ctypes_state *st, CDataObject *obj,
                                const char *ptr, Py_ssize_t write_size)
{
    if (write_size <= 0 || ptr == NULL) {
        return;
    }
    if (Py_UNLIKELY(FT_ATOMIC_LOAD_PTR_ACQUIRE(st->keepref_stack.active_frames) != NULL)) {
        CDataOwnedAnchor anchor = cdata_owned_anchor_capture(obj, ptr, write_size);
        CDataObject *loc_root = anchor.root;
        uintptr_t loc_addr = (loc_root != NULL)
            ? (uintptr_t)anchor.offset
            : (uintptr_t)ptr;
        keepref_frame_mark_enclosing(
            &st->keepref_stack, NULL, NULL, NULL, 0,
            loc_root, loc_addr, (size_t)write_size);
    }
}

/* Cycle-safe recursive search over root->b_objects (following exact dicts,
 * exact tuples, CDataObject->b_base chains + their b_objects, and live
 * writable memoryview exports) to find a live buffer owner covering the full
 * byte range [ptr, ptr + size).  Never accepts b_needsfree == 0 views as
 * buffer owners directly.  Used ONLY:
 *  (1) to pin external targets across pre-write Python callbacks
 *      (PyObject_CallObject for tuple-constructor writes, or custom
 *      __instancecheck__ in PyObject_IsInstance); and
 *  (2) on the cold error-rollback path when KeepRef_defer() fails after a
 *      Python callback may have freed or shrunk an external target buffer. */
#define CDATA_OWNER_DFS_MAX_DEPTH 64
#define CDATA_OWNER_DFS_STACK_SEEN 64
#define CDATA_OWNER_DFS_MAX_VISITED 4096

typedef struct {
    ctypes_state *st;
    uintptr_t addr;
    size_t size;
    uint64_t max_gen;
    uintptr_t expected_owner_addr;
    uint64_t expected_owner_gen;
    const void *expected_mv_mbuf;
    const void *expected_mv_obj;
    PyObject *stack_seen[CDATA_OWNER_DFS_STACK_SEEN];
    PyObject **seen;
    size_t nseen;
    size_t cap;
    size_t visit_budget;
    int heap_seen;
} CDataOwnerSearch;

static int
cdata_owner_search_seen_or_mark(CDataOwnerSearch *s, PyObject *obj)
{
    for (size_t i = 0; i < s->nseen; i++) {
        if (s->seen[i] == obj) {
            return 1;
        }
    }
    if (s->nseen == s->cap) {
        if (s->cap < CDATA_OWNER_DFS_MAX_VISITED) {
            size_t new_cap = s->cap * 2;
            if (new_cap > CDATA_OWNER_DFS_MAX_VISITED) {
                new_cap = CDATA_OWNER_DFS_MAX_VISITED;
            }
            PyObject **new_seen;
            if (s->heap_seen) {
                new_seen = PyMem_Realloc(s->seen, new_cap * sizeof(PyObject *));
            }
            else {
                new_seen = PyMem_Malloc(new_cap * sizeof(PyObject *));
                if (new_seen != NULL) {
                    memcpy(new_seen, s->seen, s->nseen * sizeof(PyObject *));
                }
            }
            if (new_seen != NULL) {
                s->seen = new_seen;
                s->cap = new_cap;
                s->heap_seen = 1;
            }
        }
    }
    if (s->nseen < s->cap) {
        s->seen[s->nseen++] = obj;
    }
    return 0;
}

static PyObject *
cdata_owner_search_dfs(CDataOwnerSearch *s, PyObject *obj, int depth)
{
    if (obj == NULL || obj == Py_None ||
        depth >= CDATA_OWNER_DFS_MAX_DEPTH || s->visit_budget == 0)
    {
        return NULL;
    }
    if (cdata_owner_search_seen_or_mark(s, obj)) {
        return NULL;
    }
    s->visit_budget--;

    if (PyDict_CheckExact(obj)) {
        Py_ssize_t pos = 0;
        PyValueBorrow key, val;
        while (_PyDict_NextBorrowed(obj, &pos, &key, &val)) {
            if (PyValue_IsObject(val)) {
                PyObject *found = cdata_owner_search_dfs(
                    s, PyValue_AsKnownObjectBorrow(val), depth + 1);
                if (found != NULL) {
                    return found;
                }
            }
        }
        return NULL;
    }
    if (PyTuple_CheckExact(obj)) {
        Py_ssize_t n = PyTuple_GET_SIZE(obj);
        for (Py_ssize_t i = 0; i < n; i++) {
            PyValueBorrow item = PyTuple_GET_VALUE(obj, i);
            if (PyValue_IsObject(item)) {
                PyObject *found = cdata_owner_search_dfs(
                    s, PyValue_AsKnownObjectBorrow(item), depth + 1);
                if (found != NULL) {
                    return found;
                }
            }
        }
        return NULL;
    }
    if (PyMemoryView_Check(obj)) {
        PyMemoryViewObject *mv = (PyMemoryViewObject *)obj;
        if ((mv->flags & _Py_MEMORYVIEW_RELEASED) == 0 &&
            mv->mbuf != NULL &&
            (mv->mbuf->flags & _Py_MANAGED_BUFFER_RELEASED) == 0)
        {
            PyObject *exp = mv->view.obj;
            if (exp != NULL && s->st != NULL && CDataObject_Check(s->st, exp)) {
                PyObject *found = cdata_owner_search_dfs(s, exp, depth + 1);
                if (found != NULL) {
                    return found;
                }
            }
            else if (mv->view.buf != NULL &&
                     mv->view.len > 0 &&
                     !mv->view.readonly &&
                     PyBuffer_IsContiguous(&mv->view, 'C'))
            {
                if (s->expected_owner_addr != 0 &&
                    ((uintptr_t)obj != s->expected_owner_addr ||
                     (const void *)mv->mbuf != s->expected_mv_mbuf ||
                     (const void *)mv->view.obj != s->expected_mv_obj))
                {
                    return NULL;
                }
                uintptr_t base = (uintptr_t)mv->view.buf;
                uintptr_t span = (uintptr_t)mv->view.len;
                if (s->addr >= base &&
                    (s->addr - base) <= span &&
                    s->size <= span - (s->addr - base))
                {
                    return obj;
                }
            }
        }
        return NULL;
    }
    if (s->st != NULL && CDataObject_Check(s->st, obj)) {
        for (CDataObject *cur = (CDataObject *)obj;
             cur != NULL;
             cur = cur->b_base)
        {
            if (cur->b_needsfree && cur->b_ptr != NULL && cur->b_size > 0) {
                int gen_ok = (s->max_gen == 0 ||
                              (cur->b_gen != 0 && cur->b_gen <= s->max_gen));
                int id_ok = (s->expected_owner_addr == 0 ||
                             ((uintptr_t)cur == s->expected_owner_addr &&
                              cur->b_gen != 0 &&
                              cur->b_gen == s->expected_owner_gen));
                uintptr_t base = (uintptr_t)cur->b_ptr;
                uintptr_t span = (uintptr_t)cur->b_size;
                if (gen_ok && id_ok &&
                    s->addr >= base &&
                    (s->addr - base) <= span &&
                    s->size <= span - (s->addr - base))
                {
                    return (PyObject *)cur;
                }
            }
            if (cur->b_objects != NULL && cur->b_objects != Py_None) {
                PyObject *found = cdata_owner_search_dfs(
                    s, cur->b_objects, depth + 1);
                if (found != NULL) {
                    return found;
                }
            }
        }
    }
    return NULL;
}

static PyObject *
cdata_find_buffer_owner(ctypes_state *st, PyObject *b_objects,
                        const char *ptr, Py_ssize_t write_size,
                        uint64_t max_gen,
                        uintptr_t expected_owner_addr,
                        uint64_t expected_owner_gen,
                        const void *expected_mv_mbuf,
                        const void *expected_mv_obj)
{
    if (b_objects == NULL || b_objects == Py_None ||
        ptr == NULL || write_size < 0)
    {
        return NULL;
    }
    CDataOwnerSearch s;
    s.st = st;
    s.addr = (uintptr_t)ptr;
    s.size = (size_t)write_size;
    s.max_gen = max_gen;
    s.expected_owner_addr = expected_owner_addr;
    s.expected_owner_gen = expected_owner_gen;
    s.expected_mv_mbuf = expected_mv_mbuf;
    s.expected_mv_obj = expected_mv_obj;
    s.seen = s.stack_seen;
    s.nseen = 0;
    s.cap = CDATA_OWNER_DFS_STACK_SEEN;
    s.visit_budget = CDATA_OWNER_DFS_MAX_VISITED;
    s.heap_seen = 0;

    PyObject *owned = cdata_owner_search_dfs(&s, b_objects, 0);
    PyObject *res = (owned != NULL) ? Py_NewRef(owned) : NULL;
    if (s.heap_seen) {
        PyMem_Free(s.seen);
    }
    return res;
}

/* Pre-write callback pin: tracks owned resizable buffers via CDataOwnedAnchor
 * and pins the live external backing owner (if any) across pre-write Python
 * callbacks (tuple construction or custom __instancecheck__). */
typedef struct {
    CDataOwnedAnchor owned;
    PyObject *pinned_objects;
    PyObject *pinned_owner;
} CDataPreWritePin;

static inline CDataPreWritePin
cdata_prewrite_pin_capture(ctypes_state *st, CDataObject *obj,
                           const char *ptr, Py_ssize_t write_size)
{
    CDataPreWritePin pin;
    pin.owned = cdata_owned_anchor_capture(obj, ptr, write_size);
    pin.pinned_objects = NULL;
    pin.pinned_owner = NULL;
    if (pin.owned.root != NULL || obj == NULL || ptr == NULL || write_size < 0) {
        return pin;
    }
    CDataObject *root = cdata_get_root(obj);
    PyObject *objs = root->b_objects;
    if (objs == NULL || objs == Py_None) {
        return pin;
    }
    pin.pinned_objects = Py_NewRef(objs);
    pin.pinned_owner = cdata_find_buffer_owner(
        st, objs, ptr, write_size, 0, 0, 0, NULL, NULL);
    if (pin.pinned_owner != NULL && st != NULL &&
        CDataObject_Check(st, pin.pinned_owner))
    {
        CDataObject *owner_cd = (CDataObject *)pin.pinned_owner;
        if (owner_cd->b_needsfree && owner_cd->b_ptr != NULL &&
            owner_cd->b_size > 0)
        {
            uintptr_t base = (uintptr_t)owner_cd->b_ptr;
            uintptr_t addr = (uintptr_t)ptr;
            uintptr_t span = (uintptr_t)owner_cd->b_size;
            if (addr >= base &&
                (addr - base) <= span &&
                (uintptr_t)write_size <= span - (addr - base))
            {
                pin.owned.root = owner_cd;
                pin.owned.offset = (Py_ssize_t)(addr - base);
            }
        }
    }
    return pin;
}

static inline char *
cdata_prewrite_pin_resolve(const CDataPreWritePin *pin, char *fallback,
                           Py_ssize_t write_size)
{
    if (pin->owned.root == NULL) {
        return fallback;
    }
    return cdata_owned_anchor_resolve(&pin->owned, write_size);
}

static inline void
cdata_prewrite_pin_release(CDataPreWritePin *pin)
{
    Py_CLEAR(pin->pinned_owner);
    Py_CLEAR(pin->pinned_objects);
}

/* Zero live_ptr, EXCEPT restore old_bytes across any sub-range covered by an
 * active, unsuperseded enclosing KeepRefFrame on the current thread whose
 * pending store has not yet committed (so a failed inner write cannot zero a
 * succeeding outer write whose keep object is still live on the call stack). */
static void
cdata_rollback_restore_enclosing(KeepRefStack *stack,
                                 CDataObject *loc_root, uintptr_t loc_addr,
                                 char *live_ptr, const void *old_bytes,
                                 Py_ssize_t size)
{
    memset(live_ptr, 0, (size_t)size);
    if (FT_ATOMIC_LOAD_PTR_ACQUIRE(stack->active_frames) == NULL) {
        return;
    }
    PyThreadState *cur_tstate = _PyThreadState_GET();
    PyMutex_Lock(&stack->lock);
    for (KeepRefFrame *f = stack->active_frames; f != NULL; f = f->prev) {
        if (f->tstate != cur_tstate ||
            FT_ATOMIC_LOAD_INT(f->stored) != 0 ||
            f->loc_superseded)
        {
            continue;
        }
        size_t rel_start = 0, rel_end = 0;
        if (keepref_loc_intersect(f->loc_root, f->loc_addr, f->loc_size,
                                  loc_root, loc_addr, (size_t)size,
                                  &rel_start, &rel_end))
        {
            memcpy(live_ptr + rel_start,
                   (const char *)old_bytes + rel_start,
                   rel_end - rel_start);
        }
    }
    PyMutex_Unlock(&stack->lock);
}

/* Safe cold-path rollback when KeepRef_defer() fails AFTER we wrote into ptr.
 * Never writes if an overlapping inner KeepRef superseded us, if any byte in
 * [live_ptr, live_ptr + size) was modified by an external writer (buffer
 * protocol, memoryview, struct.pack_into, BytesIO.readinto, backing bytearray,
 * or foreign C call) since our write, or if a callback may have freed or
 * shrunk an external target buffer. */
static void
cdata_rollback_write(ctypes_state *st, const CDataOwnedAnchor *anchor,
                     CDataObject *target, char *ptr,
                     const void *old_bytes, const void *written_bytes,
                     Py_ssize_t size, const KeepRefDeferred *deferred)
{
    if (size <= 0 || deferred->superseded) {
        return;
    }
    if (!deferred->callback_may_have_run) {
        /* Pure OOM before any Python callback: ptr is guaranteed live and
           b_objects was not mutated, so restore exact previous bytes. */
        memcpy(ptr, old_bytes, (size_t)size);
        return;
    }
    if (anchor->root != NULL) {
        char *live_ptr = cdata_owned_anchor_resolve(anchor, size);
        if (live_ptr != NULL &&
            memcmp(live_ptr, written_bytes, (size_t)size) == 0)
        {
            cdata_rollback_restore_enclosing(
                &st->keepref_stack, anchor->root, (uintptr_t)anchor->offset,
                live_ptr, old_bytes, size);
        }
        return;
    }
    if (deferred->has_pre_owner && deferred->pre_owner_addr == 0) {
        return;
    }
    CDataObject *root = cdata_get_root(target);
    PyObject *owner = NULL;
    if (root != NULL && root->b_objects != NULL && root->b_objects != Py_None) {
        owner = cdata_find_buffer_owner(
            st, root->b_objects, ptr, size,
            deferred->pre_gen,
            deferred->pre_owner_addr, deferred->pre_owner_gen,
            deferred->pre_mv_mbuf, deferred->pre_mv_obj);
    }
    if (owner != NULL) {
        if (memcmp(ptr, written_bytes, (size_t)size) == 0) {
            cdata_rollback_restore_enclosing(
                &st->keepref_stack, NULL, (uintptr_t)ptr,
                ptr, old_bytes, size);
        }
        Py_DECREF(owner);
    }
}

static inline int
KeepRef_defer(CDataObject *target, Py_ssize_t index, PyObject *keep,
              KeepRefDeferred *deferred,
              const CDataOwnedAnchor *anchor, const char *write_ptr,
              Py_ssize_t write_size)
{
    CDataObject *loc_root = (anchor != NULL) ? anchor->root : NULL;
    uintptr_t loc_addr = (loc_root != NULL)
        ? (uintptr_t)anchor->offset
        : (uintptr_t)write_ptr;
    size_t loc_size = (write_size > 0) ? (size_t)write_size : 0;
    return KeepRef_defer_loc(target, index, keep, deferred,
                             loc_root, loc_addr, loc_size);
}

static inline int
KeepRef_loc(CDataObject *target, Py_ssize_t index, PyObject *keep,
            const CDataOwnedAnchor *anchor, const char *write_ptr,
            Py_ssize_t write_size)
{
    CDataObject *loc_root = (anchor != NULL) ? anchor->root : NULL;
    uintptr_t loc_addr = (loc_root != NULL)
        ? (uintptr_t)anchor->offset
        : (uintptr_t)write_ptr;
    size_t loc_size = (write_size > 0) ? (size_t)write_size : 0;
    int res;
    Py_BEGIN_CRITICAL_SECTION(target);
    res = KeepRef_lock_held(target, index, keep, NULL,
                            loc_root, loc_addr, loc_size);
    Py_END_CRITICAL_SECTION();
    return res;
}

/*
  For pointer-storing setfuncs (O_set, z_set, Z_set), validate into staged
  first, write into ptr BEFORE KeepRef_defer (matching upstream ordering so
  re-entrant callbacks inside KeepRef can never cause a post-KeepRef UAF),
  and roll back safely only if KeepRef_defer fails without being superseded.
*/
static int
ctypes_setfunc_and_keepref(ctypes_state *st, CDataObject *mem, SETFUNC setfunc,
                           PyObject *value, Py_ssize_t index,
                           Py_ssize_t size, char *ptr)
{
    PyObject *result;
    if (size == (Py_ssize_t)sizeof(void *) &&
        (setfunc == _ctypes_get_fielddesc("O")->setfunc ||
         setfunc == _ctypes_get_fielddesc("z")->setfunc ||
         setfunc == _ctypes_get_fielddesc("Z")->setfunc))
    {
        CDataOwnedAnchor dst_anchor = cdata_owned_anchor_capture(
            mem, ptr, (Py_ssize_t)sizeof(void *));
        if (setfunc == _ctypes_get_fielddesc("O")->setfunc) {
            PyValueBorrow val_b = PyValue_FromObjectBorrow(value);
            if (PyValue_IsInline(val_b) && !_Py_IsImmortal(value)) {
                if ((((uintptr_t)ptr) & (sizeof(void *) - 1)) != 0) {
                    ctypes_inline_box_cache_mark_unaligned(st->inline_box_cache);
                }
                if (dst_anchor.root == NULL) {
                    CDataObject *root = cdata_get_root(mem);
                    if (root->b_objects != NULL && root->b_objects != Py_None) {
                        PyObject *owner = cdata_find_buffer_owner(
                            st, root->b_objects, ptr,
                            (Py_ssize_t)sizeof(void *),
                            0, 0, 0, NULL, NULL);
                        if (owner != NULL) {
                            int tr = 0;
                            if (PyMemoryView_Check(owner)) {
                                tr = ctypes_inline_box_cache_track_mv(
                                    st->inline_box_cache, owner);
                            }
                            Py_DECREF(owner);
                            if (tr < 0) {
                                return -1;
                            }
                        }
                    }
                }
            }
        }
        void *staged = NULL;
        result = setfunc(&staged, value, size);
        if (result == NULL) {
            return -1;
        }
        void *old_val = NULL;
        memcpy(&old_val, ptr, sizeof(void *));
        memcpy(ptr, &staged, sizeof(void *));
        /* KeepRef_defer steals a refcount from its third argument while
           keeping any displaced b_objects entry alive until released below. */
        KeepRefDeferred deferred;
        if (KeepRef_defer(mem, index, result, &deferred,
                          &dst_anchor, ptr, (Py_ssize_t)sizeof(void *)) < 0)
        {
            cdata_rollback_write(st, &dst_anchor, mem, ptr, &old_val, &staged,
                                 (Py_ssize_t)sizeof(void *), &deferred);
            KeepRefDeferred_Release(&deferred);
            return -1;
        }
        KeepRefDeferred_Release(&deferred);
        return 0;
    }

    result = setfunc(ptr, value, size);
    if (result == NULL) {
        return -1;
    }
    Py_ssize_t byte_size = size;
    if (byte_size > 0xFFFF &&
        setfunc != _ctypes_get_fielddesc("s")->setfunc &&
        setfunc != _ctypes_get_fielddesc("U")->setfunc)
    {
        /* Packed bitfield size: (num_bits << 16) | low_bit. */
        byte_size = ((byte_size >> 16) + (byte_size & 0xFFFF) + 7) >> 3;
    }
    CDataOwnedAnchor dst_anchor = cdata_owned_anchor_capture(mem, ptr, byte_size);
    /* KeepRef_loc steals a refcount from its third argument. */
    return KeepRef_loc(mem, index, result, &dst_anchor, ptr, byte_size);
}

/*
  Helper function for PyCData_set below.
  Writes into ptr BEFORE KeepRef_defer (matching upstream ordering so
  re-entrant callbacks inside KeepRef cannot cause a UAF write on success),
  while saving old bytes for safe rollback on KeepRef failure.
*/
static int
_PyCData_set(ctypes_state *st,
             CDataObject *dst, PyObject *type, SETFUNC setfunc, PyObject *value,
             Py_ssize_t index, Py_ssize_t size, char *ptr)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(dst);
    CDataObject *src;
    int err;

    if (setfunc) {
        return ctypes_setfunc_and_keepref(st, dst, setfunc, value, index, size, ptr);
    }
    if (!CDataObject_Check(st, value)) {
        StgInfo *info;
        if (PyStgInfo_FromType(st, type, &info) < 0) {
            return -1;
        }
        if (info && info->setfunc) {
            return ctypes_setfunc_and_keepref(st, dst, info->setfunc, value,
                                              index, size, ptr);
        }
        /*
           If value is a tuple, we try to call the type with the tuple
           and use the result!
        */
        assert(PyType_Check(type));
        if (PyTuple_Check(value)) {
            CDataPreWritePin dst_pin = cdata_prewrite_pin_capture(
                st, dst, ptr, size);
            PyObject *ob;
            int result;
            ob = PyObject_CallObject(type, value);
            if (ob == NULL) {
                _ctypes_extend_error(PyExc_RuntimeError, "(%s) ",
                                  ((PyTypeObject *)type)->tp_name);
                cdata_prewrite_pin_release(&dst_pin);
                return -1;
            }
            char *live_ptr = cdata_prewrite_pin_resolve(&dst_pin, ptr, size);
            if (live_ptr == NULL) {
                Py_DECREF(ob);
                cdata_prewrite_pin_release(&dst_pin);
                PyErr_SetString(
                    PyExc_ValueError,
                    "ctypes destination buffer invalidated during assignment");
                return -1;
            }
            result = _PyCData_set(st, dst, type, setfunc, ob,
                                  index, size, live_ptr);
            Py_DECREF(ob);
            cdata_prewrite_pin_release(&dst_pin);
            return result;
        } else if (value == Py_None && PyCPointerTypeObject_Check(st, type)) {
            *(void **)ptr = NULL;
            keepref_frame_mark_direct_write(st, dst, ptr,
                                            (Py_ssize_t)sizeof(void *));
            return 0;
        } else {
            PyErr_Format(PyExc_TypeError,
                         "expected %s instance, got %s",
                         ((PyTypeObject *)type)->tp_name,
                         Py_TYPE(value)->tp_name);
            return -1;
        }
    }
    src = (CDataObject *)value;
    CDataPreWritePin isinst_pin = {{NULL, 0}, NULL, NULL};
    int has_isinst_pin = 0;

    if (PyType_Check(type) && Py_IS_TYPE(value, (PyTypeObject *)type)) {
        err = 1;
    }
    else {
        isinst_pin = cdata_prewrite_pin_capture(st, dst, ptr, size);
        has_isinst_pin = 1;
        err = PyObject_IsInstance(value, type);
        if (err == -1) {
            cdata_prewrite_pin_release(&isinst_pin);
            return -1;
        }
        char *live_ptr = cdata_prewrite_pin_resolve(&isinst_pin, ptr, size);
        if (live_ptr == NULL) {
            cdata_prewrite_pin_release(&isinst_pin);
            PyErr_SetString(
                PyExc_ValueError,
                "ctypes destination buffer invalidated during assignment");
            return -1;
        }
        ptr = live_ptr;
    }
    if (err) {
        char old_stack[256];
        char written_stack[256];
        char *old_buf = old_stack;
        char *written_buf = written_stack;
        if (size > (Py_ssize_t)sizeof(old_stack)) {
            old_buf = PyMem_Malloc((size_t)size);
            if (old_buf == NULL) {
                if (has_isinst_pin) {
                    cdata_prewrite_pin_release(&isinst_pin);
                }
                PyErr_NoMemory();
                return -1;
            }
            written_buf = PyMem_RawMalloc((size_t)size);
            if (written_buf == NULL) {
                PyMem_Free(old_buf);
                if (has_isinst_pin) {
                    cdata_prewrite_pin_release(&isinst_pin);
                }
                PyErr_NoMemory();
                return -1;
            }
        }
        CDataOwnedAnchor dst_anchor = cdata_owned_anchor_capture(dst, ptr, size);
        PyObject *keep = NULL;
        Py_BEGIN_CRITICAL_SECTION(src);
        keep = Py_XNewRef(GetKeepedObjects(src));
        if (keep != NULL && size > 0) {
            memcpy(old_buf, ptr, (size_t)size);
            memmove(ptr, src->b_ptr, (size_t)size);
            memcpy(written_buf, ptr, (size_t)size);
        }
        Py_END_CRITICAL_SECTION();
        if (keep == NULL) {
            if (old_buf != old_stack) {
                PyMem_RawFree(written_buf);
                PyMem_Free(old_buf);
            }
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }
        KeepRefDeferred deferred;
        if (KeepRef_defer(dst, index, keep, &deferred,
                          &dst_anchor, ptr, size) < 0)
        {
            cdata_rollback_write(st, &dst_anchor, dst, ptr,
                                 old_buf, written_buf, size, &deferred);
            KeepRefDeferred_Release(&deferred);
            if (old_buf != old_stack) {
                PyMem_RawFree(written_buf);
                PyMem_Free(old_buf);
            }
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }
        KeepRefDeferred_Release(&deferred);
        if (old_buf != old_stack) {
            PyMem_RawFree(written_buf);
            PyMem_Free(old_buf);
        }
        if (has_isinst_pin) {
            cdata_prewrite_pin_release(&isinst_pin);
        }
        return 0;
    }

    if (PyCPointerTypeObject_Check(st, type)
        && ArrayObject_Check(st, value)) {
        PyObject *keep;
        void *src_ptr;

        StgInfo *p1, *p2;
        if (PyStgInfo_FromObject(st, value, &p1) < 0) {
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }
        assert(p1); /* Cannot be NULL for array instances */
        if (PyStgInfo_FromType(st, type, &p2) < 0) {
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }
        assert(p2); /* Cannot be NULL for pointer types */

        if (p1->proto != p2->proto) {
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            PyErr_Format(PyExc_TypeError,
                         "incompatible types, %s instance instead of %s instance",
                         Py_TYPE(value)->tp_name,
                         ((PyTypeObject *)type)->tp_name);
            return -1;
        }
        Py_BEGIN_CRITICAL_SECTION(src);
        keep = GetKeepedObjects(src);
        Py_XINCREF(keep);
        src_ptr = src->b_ptr;
        Py_END_CRITICAL_SECTION();
        if (keep == NULL) {
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }

        /*
          We are assigning an array object to a field which represents
          a pointer. This has the same effect as converting an array
          into a pointer. So, again, we have to keep the whole object
          pointed to (which is the array in this case) alive, and not
          only it's object list.  So we create a tuple, containing
          b_objects list PLUS the array itself, and return that!
        */
        PyObject *keep_tuple = _PyTuple_PackValues(
            2, (PyValueBorrow[]){PyValue_FromObjectBorrow(keep),
                                 PyValue_FromObjectBorrow(value)});
        Py_DECREF(keep);
        if (keep_tuple == NULL) {
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }
        CDataOwnedAnchor dst_anchor = cdata_owned_anchor_capture(
            dst, ptr, (Py_ssize_t)sizeof(void *));
        void *old_ptr = NULL;
        memcpy(&old_ptr, ptr, sizeof(void *));
        memcpy(ptr, &src_ptr, sizeof(void *));
        KeepRefDeferred deferred;
        if (KeepRef_defer(dst, index, keep_tuple, &deferred,
                          &dst_anchor, ptr, (Py_ssize_t)sizeof(void *)) < 0)
        {
            cdata_rollback_write(st, &dst_anchor, dst, ptr, &old_ptr, &src_ptr,
                                 (Py_ssize_t)sizeof(void *), &deferred);
            KeepRefDeferred_Release(&deferred);
            if (has_isinst_pin) {
                cdata_prewrite_pin_release(&isinst_pin);
            }
            return -1;
        }
        if (!deferred.superseded && dst_anchor.root != NULL) {
            void *cur_src_ptr;
            Py_BEGIN_CRITICAL_SECTION(src);
            cur_src_ptr = src->b_ptr;
            Py_END_CRITICAL_SECTION();
            if (cur_src_ptr != src_ptr) {
                char *live_ptr = cdata_owned_anchor_resolve(
                    &dst_anchor, (Py_ssize_t)sizeof(void *));
                if (live_ptr != NULL &&
                    memcmp(live_ptr, &src_ptr, sizeof(void *)) == 0)
                {
                    memcpy(live_ptr, &cur_src_ptr, sizeof(void *));
                }
            }
        }
        KeepRefDeferred_Release(&deferred);
        if (has_isinst_pin) {
            cdata_prewrite_pin_release(&isinst_pin);
        }
        return 0;
    }
    if (has_isinst_pin) {
        cdata_prewrite_pin_release(&isinst_pin);
    }
    PyErr_Format(PyExc_TypeError,
                 "incompatible types, %s instance instead of %s instance",
                 Py_TYPE(value)->tp_name,
                 ((PyTypeObject *)type)->tp_name);
    return -1;
}

/*
 * Set a slice in object 'dst', which has the type 'type',
 * to the value 'value'.
 */
int
PyCData_set(ctypes_state *st,
          PyObject *dst, PyObject *type, SETFUNC setfunc, PyObject *value,
          Py_ssize_t index, Py_ssize_t size, char *ptr)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(dst);

    CDataObject *mem = (CDataObject *)dst;

    if (!CDataObject_Check(st, dst)) {
        PyErr_SetString(PyExc_TypeError,
                        "not a ctype instance");
        return -1;
    }

    return _PyCData_set(st, mem, type, setfunc, value,
                        index, size, ptr);
}


/******************************************************************/
static PyObject *
GenericPyCData_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    return generic_pycdata_new(st, type, args, kwds);
}

static inline PyObject *
generic_pycdata_new(ctypes_state *st,
                    PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    CDataObject *obj;

    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)type, &info) < 0) {
        return NULL;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return NULL;
    }

    stginfo_set_dict_final(info);

    obj = (CDataObject *)type->tp_alloc(type, 0);
    if (!obj)
        return NULL;

    obj->b_base = NULL;
    obj->b_index = 0;
    obj->b_objects = NULL;
    obj->b_length = info->length;

    if (-1 == PyCData_MallocBuffer(st, obj, info)) {
        Py_DECREF(obj);
        return NULL;
    }
    return (PyObject *)obj;
}
/*****************************************************************/
/*
  PyCFuncPtr_Type
*/

static inline void
atomic_xsetref(PyObject **field, PyObject *value)
{
#ifdef Py_GIL_DISABLED
    PyObject *old = *field;
    _Py_atomic_store_ptr(field, value);
    Py_XDECREF(old);
#else
    Py_XSETREF(*field, value);
#endif
}
/*
    This function atomically loads the reference from *field, and
    tries to get a new reference to it. If the incref fails,
    it acquires critical section of obj and returns a new reference to the *field.
    In the general case, this avoids contention on acquiring the critical section.
*/
static inline PyObject *
atomic_xgetref(PyObject *obj, PyObject **field)
{
#ifdef Py_GIL_DISABLED
    PyObject *value = _Py_atomic_load_ptr(field);
    if (value == NULL) {
        return NULL;
    }
    if (_Py_TryIncrefCompare(field, value)) {
        return value;
    }
    Py_BEGIN_CRITICAL_SECTION(obj);
    value = Py_XNewRef(*field);
    Py_END_CRITICAL_SECTION();
    return value;
#else
    return Py_XNewRef(*field);
#endif
}

static int
_validate_paramflags(ctypes_state *st, PyTypeObject *type, PyObject *paramflags, PyObject *argtypes);



/*[clinic input]
@critical_section
@setter
@deleter
_ctypes.CFuncPtr.errcheck
[clinic start generated code]*/

static int
_ctypes_CFuncPtr_errcheck_set_impl(PyCFuncPtrObject *self, PyObject *value)
/*[clinic end generated code: output=6580cf1ffdf3b9fb input=bcd5d3ed1a0c36e9]*/
{
    if (value && !PyCallable_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "the errcheck attribute must be callable");
        return -1;
    }
    Py_XINCREF(value);
    atomic_xsetref(&self->errcheck, value);
    return 0;
}

/*[clinic input]
@critical_section
@getter
_ctypes.CFuncPtr.errcheck

a function to check for errors
[clinic start generated code]*/

static PyObject *
_ctypes_CFuncPtr_errcheck_get_impl(PyCFuncPtrObject *self)
/*[clinic end generated code: output=dfa6fb5c6f90fd14 input=4672135fef37819f]*/
{
    if (self->errcheck) {
        return Py_NewRef(self->errcheck);
    }
    Py_RETURN_NONE;
}

/*[clinic input]
@setter
@deleter
@critical_section
_ctypes.CFuncPtr.restype
[clinic start generated code]*/

static int
_ctypes_CFuncPtr_restype_set_impl(PyCFuncPtrObject *self, PyObject *value)
/*[clinic end generated code: output=0be0a086abbabf18 input=ffc941a26dbb31f3]*/
{
    PyObject *checker;
    if (value == NULL) {
        atomic_xsetref(&self->restype, NULL);
        atomic_xsetref(&self->checker, NULL);
        return 0;
    }
    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *info;
    if (PyStgInfo_FromType(st, value, &info) < 0) {
        return -1;
    }
    if (value != Py_None && !info && !PyCallable_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "restype must be a type, a callable, or None");
        return -1;
    }
    if (PyObject_GetOptionalAttr(value, &_Py_ID(_check_retval_), &checker) < 0) {
        return -1;
    }
    Py_INCREF(value);
    atomic_xsetref(&self->checker, checker);
    atomic_xsetref(&self->restype, value);
    return 0;
}

/*[clinic input]
@getter
@critical_section
_ctypes.CFuncPtr.restype

specify the result type
[clinic start generated code]*/

static PyObject *
_ctypes_CFuncPtr_restype_get_impl(PyCFuncPtrObject *self)
/*[clinic end generated code: output=c8f44cd16f1dee5e input=5e3ed95116204fd2]*/
{
    if (self->restype) {
        return Py_NewRef(self->restype);
    }
    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *info;
    if (PyStgInfo_FromObject(st, (PyObject *)self, &info) < 0) {
        return NULL;
    }
    assert(info); /* Cannot be NULL for PyCFuncPtrObject instances */
    if (info->restype) {
        return Py_NewRef(info->restype);
    } else {
        Py_RETURN_NONE;
    }
}

/*[clinic input]
@setter
@deleter
@critical_section
_ctypes.CFuncPtr.argtypes
[clinic start generated code]*/

static int
_ctypes_CFuncPtr_argtypes_set_impl(PyCFuncPtrObject *self, PyObject *value)
/*[clinic end generated code: output=596a36e2ae89d7d1 input=fd012f1fd7cc35be]*/
{
    if (value == NULL || value == Py_None) {
        atomic_xsetref(&self->argtypes, NULL);
        atomic_xsetref(&self->converters, NULL);
    } else {
        PyTypeObject *type = Py_TYPE(self);
        ctypes_state *st = get_module_state_by_def(Py_TYPE(type));

        PyObject *converters = converters_from_argtypes(st, value);
        if (!converters)
            return -1;

        /* Verify paramflags again due to constraints with argtypes */
        if (!_validate_paramflags(st, type, self->paramflags, value)) {
            Py_DECREF(converters);
            return -1;
        }
        atomic_xsetref(&self->converters, converters);
        Py_INCREF(value);
        atomic_xsetref(&self->argtypes, value);
    }
    return 0;
}

/*[clinic input]
@getter
@critical_section
_ctypes.CFuncPtr.argtypes

specify the argument types
[clinic start generated code]*/

static PyObject *
_ctypes_CFuncPtr_argtypes_get_impl(PyCFuncPtrObject *self)
/*[clinic end generated code: output=c46b05a1b0f99172 input=37a8a545a56f8ae2]*/
{
    if (self->argtypes) {
        return Py_NewRef(self->argtypes);
    }
    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *info;
    if (PyStgInfo_FromObject(st, (PyObject *)self, &info) < 0) {
        return NULL;
    }
    assert(info); /* Cannot be NULL for PyCFuncPtrObject instances */
    if (info->argtypes) {
        return Py_NewRef(info->argtypes);
    } else {
        Py_RETURN_NONE;
    }
}

static PyGetSetDef PyCFuncPtr_getsets[] = {
    _CTYPES_CFUNCPTR_ERRCHECK_GETSETDEF
    _CTYPES_CFUNCPTR_RESTYPE_GETSETDEF
    _CTYPES_CFUNCPTR_ARGTYPES_GETSETDEF
    { NULL, NULL }
};

#ifdef MS_WIN32
static PPROC FindAddress(void *handle, const char *name, PyObject *type)
{
    PPROC address;
#ifdef MS_WIN64
    /* win64 has no stdcall calling conv, so it should
       also not have the name mangling of it.
    */
    Py_BEGIN_ALLOW_THREADS
    address = (PPROC)GetProcAddress(handle, name);
    Py_END_ALLOW_THREADS
    return address;
#else
    char *mangled_name;
    int i;

    Py_BEGIN_ALLOW_THREADS
    address = (PPROC)GetProcAddress(handle, name);
    Py_END_ALLOW_THREADS
    if (address)
        return address;
    if (((size_t)name & ~0xFFFF) == 0) {
        return NULL;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)type, &info) < 0) {
        return NULL;
    }
    /* It should not happen that info is NULL, but better be safe */
    if (info==NULL || info->flags & FUNCFLAG_CDECL)
        return address;

    /* for stdcall, try mangled names:
       funcname -> _funcname@<n>
       where n is 0, 4, 8, 12, ..., 128
     */
    mangled_name = alloca(strlen(name) + 1 + 1 + 1 + 3); /* \0 _ @ %d */
    if (!mangled_name)
        return NULL;
    for (i = 0; i < 32; ++i) {
        sprintf(mangled_name, "_%s@%d", name, i*4);
        Py_BEGIN_ALLOW_THREADS
        address = (PPROC)GetProcAddress(handle, mangled_name);
        Py_END_ALLOW_THREADS
        if (address)
            return address;
    }
    return NULL;
#endif
}
#endif

/* Return 1 if usable, 0 else and exception set. */
static int
_check_outarg_type(ctypes_state *st, PyObject *arg, Py_ssize_t index)
{
    if (PyCPointerTypeObject_Check(st, arg)) {
        return 1;
    }
    if (PyCArrayTypeObject_Check(st, arg)) {
        return 1;
    }
    StgInfo *info;
    if (PyStgInfo_FromType(st, arg, &info) < 0) {
        return -1;
    }
    if (info
        /* simple pointer types, c_void_p, c_wchar_p, BSTR, ... */
        && PyUnicode_Check(info->proto)
/* We only allow c_void_p, c_char_p and c_wchar_p as a simple output parameter type */
        && (strchr("PzZ", PyUnicode_AsUTF8(info->proto)[0]))) {
        return 1;
    }

    PyErr_Format(PyExc_TypeError,
                 "'out' parameter %d must be a pointer type, not %s",
                 Py_SAFE_DOWNCAST(index, Py_ssize_t, int),
                 PyType_Check(arg) ?
                 ((PyTypeObject *)arg)->tp_name :
             Py_TYPE(arg)->tp_name);
    return 0;
}

/* Returns 1 on success, 0 on error */
static int
_validate_paramflags(ctypes_state *st, PyTypeObject *type, PyObject *paramflags, PyObject *argtypes)
{
    Py_ssize_t i, len;

    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)type, &info) < 0) {
        return 0;
    }
    if (!info) {
        PyErr_SetString(PyExc_TypeError,
                        "abstract class");
        return 0;
    }
    if (argtypes == NULL) {
        argtypes = info->argtypes;
    }

    if (paramflags == NULL || argtypes == NULL) {
        return 1;
    }

    if (!PyTuple_Check(paramflags)) {
        PyErr_SetString(PyExc_TypeError,
                        "paramflags must be a tuple or None");
        return 0;
    }

    len = PyTuple_GET_SIZE(paramflags);
    if (len != PyTuple_GET_SIZE(argtypes)) {
        PyErr_SetString(PyExc_ValueError,
                        "paramflags must have the same length as argtypes");
        return 0;
    }

    for (i = 0; i < len; ++i) {
        PyValue item_v = PyTuple_GetValue(paramflags, i);
        PyObject *item = PyValue_IsNull(item_v) ? NULL : _PyValue_AsObjectStealAt(item_v, BOX_SITE_TUPLE);
        if (item == NULL) {
            return 0;
        }
        int flag;
        PyObject *name = Py_None;
        PyObject *defval;
        PyObject *typ;
        if (!PyArg_ParseTuple(item, "i|OO", &flag, &name, &defval) ||
            !(name == Py_None || PyUnicode_Check(name)))
        {
            Py_DECREF(item);
            PyErr_SetString(PyExc_TypeError,
                   "paramflags must be a sequence of (int [,string [,value]]) tuples");
            return 0;
        }
        Py_DECREF(item);
        switch (flag & (PARAMFLAG_FIN | PARAMFLAG_FOUT | PARAMFLAG_FLCID)) {
        case 0:
        case PARAMFLAG_FIN:
        case PARAMFLAG_FIN | PARAMFLAG_FLCID:
        case PARAMFLAG_FIN | PARAMFLAG_FOUT:
            break;
        case PARAMFLAG_FOUT: {
            PyValue typ_v = PyTuple_GetValue(argtypes, i);
            if (PyValue_IsNull(typ_v)) {
                return 0;
            }
            typ = _PyValue_AsObjectStealAt(typ_v, BOX_SITE_TUPLE);
            if (typ == NULL) {
                return 0;
            }
            int ok = _check_outarg_type(st, typ, i+1);
            Py_DECREF(typ);
            if (!ok) {
                return 0;
            }
            break;
        }
        default:
            PyErr_Format(PyExc_TypeError,
                         "paramflag value %d not supported",
                         flag);
            return 0;
        }
    }
    return 1;
}

static int
_get_name(PyObject *obj, void *arg)
{
    const char **pname = (const char **)arg;
#ifdef MS_WIN32
    if (PyLong_Check(obj)) {
        /* We have to use MAKEINTRESOURCEA for Windows CE.
           Works on Windows as well, of course.
        */
        *pname = MAKEINTRESOURCEA(PyLong_AsUnsignedLongMask(obj) & 0xFFFF);
        return 1;
    }
#endif
    if (PyBytes_Check(obj)) {
        *pname = PyBytes_AS_STRING(obj);
        return *pname ? 1 : 0;
    }
    if (PyUnicode_Check(obj)) {
        *pname = PyUnicode_AsUTF8(obj);
        return *pname ? 1 : 0;
    }
    PyErr_SetString(PyExc_TypeError,
                    "function name must be string, bytes object or integer");
    return 0;
}


static PyObject *
PyCFuncPtr_FromDll(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    const char *name;
    int (* address)(void);
    PyObject *ftuple;
    PyObject *dll;
    PyObject *obj;
    PyCFuncPtrObject *self;
    void *handle;
    PyObject *paramflags = NULL;

    if (!PyArg_ParseTuple(args, "O|O", &ftuple, &paramflags))
        return NULL;
    if (paramflags == Py_None)
        paramflags = NULL;

    ftuple = _PyValue_SequenceTuple(PyValue_FromObjectBorrow(ftuple));
    if (!ftuple)
        /* Here ftuple is a borrowed reference */
        return NULL;

    if (!PyArg_ParseTuple(ftuple, "O&O;illegal func_spec argument",
                          _get_name, &name, &dll))
    {
        Py_DECREF(ftuple);
        return NULL;
    }

#ifdef MS_WIN32
    if (PySys_Audit("ctypes.dlsym",
                    ((uintptr_t)name & ~0xFFFF) ? "Os" : "On",
                    dll, name) < 0) {
        Py_DECREF(ftuple);
        return NULL;
    }
#else
    if (PySys_Audit("ctypes.dlsym", "Os", dll, name) < 0) {
        Py_DECREF(ftuple);
        return NULL;
    }
#endif

    obj = PyObject_GetAttrString(dll, "_handle");
    if (!obj) {
        Py_DECREF(ftuple);
        return NULL;
    }
    if (!PyLong_Check(obj)) {
        PyErr_SetString(PyExc_TypeError,
                        "the _handle attribute of the second argument must be an integer");
        Py_DECREF(ftuple);
        Py_DECREF(obj);
        return NULL;
    }
    handle = (void *)_PyValue_IntAsVoidPtr(PyValue_FromObjectBorrow(obj));
    Py_DECREF(obj);
    if (PyErr_Occurred()) {
        PyErr_SetString(PyExc_ValueError,
                        "could not convert the _handle attribute to a pointer");
        Py_DECREF(ftuple);
        return NULL;
    }

#undef USE_DLERROR
#ifdef MS_WIN32
    address = FindAddress(handle, name, (PyObject *)type);
    if (!address) {
        if (!IS_INTRESOURCE(name))
            PyErr_Format(PyExc_AttributeError,
                         "function '%s' not found",
                         name);
        else
            PyErr_Format(PyExc_AttributeError,
                         "function ordinal %d not found",
                         (WORD)(size_t)name);
        Py_DECREF(ftuple);
        return NULL;
    }
#else
    #ifdef __CYGWIN__
        //dlerror() isn't very helpful on cygwin */
    #else
        #define USE_DLERROR
        /* dlerror() always returns the latest error.
         *
         * Clear the previous value before calling dlsym(),
         * to ensure we can tell if our call resulted in an error.
         */
        (void)dlerror();
    #endif
    address = (PPROC)dlsym(handle, name);

    if (!address) {
    #ifdef USE_DLERROR
        const char *dlerr = dlerror();
        if (dlerr) {
            _PyErr_SetLocaleString(PyExc_AttributeError, dlerr);
            Py_DECREF(ftuple);
            return NULL;
        }
    #endif
        PyErr_Format(PyExc_AttributeError, "function '%s' not found", name);
        Py_DECREF(ftuple);
        return NULL;
    }
#endif
#undef USE_DLERROR
    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    if (!_validate_paramflags(st, type, paramflags, NULL)) {
        Py_DECREF(ftuple);
        return NULL;
    }

    self = (PyCFuncPtrObject *)generic_pycdata_new(st, type, args, kwds);
    if (!self) {
        Py_DECREF(ftuple);
        return NULL;
    }

    self->paramflags = Py_XNewRef(paramflags);

    // No other threads can have this object, no need to
    // lock it.
    *(void **)self->b_ptr = address;
    Py_INCREF(dll);
    Py_DECREF(ftuple);
    if (-1 == KeepRef((CDataObject *)self, 0, dll)) {
        Py_DECREF((PyObject *)self);
        return NULL;
    }

    self->callable = Py_NewRef(self);
    return (PyObject *)self;
}

#ifdef MS_WIN32
static PyObject *
PyCFuncPtr_FromVtblIndex(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    PyCFuncPtrObject *self;
    int index;
    char *name = NULL;
    PyObject *paramflags = NULL;
    GUID *iid = NULL;
    Py_ssize_t iid_len = 0;

    if (!PyArg_ParseTuple(args, "is|Oz#", &index, &name, &paramflags, &iid, &iid_len))
        return NULL;
    if (paramflags == Py_None)
        paramflags = NULL;

    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    if (!_validate_paramflags(st, type, paramflags, NULL)) {
        return NULL;
    }
    self = (PyCFuncPtrObject *)generic_pycdata_new(st, type, args, kwds);
    self->index = index + 0x1000;
    self->paramflags = Py_XNewRef(paramflags);
    if (iid_len == sizeof(GUID))
        self->iid = iid;
    return (PyObject *)self;
}
#endif

/*
  PyCFuncPtr_new accepts different argument lists in addition to the standard
  _basespec_ keyword arg:

  one argument form
  "i" - function address
  "O" - must be a callable, creates a C callable function

  two or more argument forms (the third argument is a paramflags tuple)
  "(sO)|..." - (function name, dll object (with an integer handle)), paramflags
  "(iO)|..." - (function ordinal, dll object (with an integer handle)), paramflags
  "is|..." - vtable index, method name, creates callable calling COM vtbl
*/
static PyObject *
PyCFuncPtr_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    PyCFuncPtrObject *self;
    PyObject *callable;
    CThunkObject *thunk;

    if (PyTuple_GET_SIZE(args) == 0)
        return GenericPyCData_new(type, args, kwds);

    PyValue arg0_v = PyTuple_GetValue(args, 0);
    PyObject *arg0 = PyValue_IsNull(arg0_v) ? NULL : _PyValue_AsObjectStealAt(arg0_v, BOX_SITE_TUPLE);
    if (arg0 == NULL) {
        return NULL;
    }
    int arg0_is_tuple = PyTuple_Check(arg0);
    int arg0_is_long = PyLong_Check(arg0);
    void *ptr = NULL;
    if (1 == PyTuple_GET_SIZE(args) && arg0_is_long) {
        ptr = _PyValue_IntAsVoidPtr(PyValue_FromObjectBorrow(arg0));
    }
    Py_DECREF(arg0);

    if (arg0_is_tuple)
        return PyCFuncPtr_FromDll(type, args, kwds);

#ifdef MS_WIN32
    if (2 <= PyTuple_GET_SIZE(args) && arg0_is_long)
        return PyCFuncPtr_FromVtblIndex(type, args, kwds);
#endif

    if (1 == PyTuple_GET_SIZE(args) && arg0_is_long) {
        CDataObject *ob;
        if (ptr == NULL && PyErr_Occurred())
            return NULL;
        ob = (CDataObject *)GenericPyCData_new(type, args, kwds);
        if (ob == NULL)
            return NULL;
        *(void **)ob->b_ptr = ptr;
        return (PyObject *)ob;
    }

    if (!PyArg_ParseTuple(args, "O", &callable))
        return NULL;
    if (!PyCallable_Check(callable)) {
        PyErr_SetString(PyExc_TypeError,
                        "argument must be callable or integer function address");
        return NULL;
    }

    /* XXX XXX This would allow passing additional options.  For COM
       method *implementations*, we would probably want different
       behaviour than in 'normal' callback functions: return a HRESULT if
       an exception occurs in the callback, and print the traceback not
       only on the console, but also to OutputDebugString() or something
       like that.
    */
/*
    if (kwds && _PyDict_GetItemIdWithError(kwds, &PyId_options)) {
        ...
    }
    else if (PyErr_Occurred()) {
        return NULL;
    }
*/

    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)type, &info) < 0) {
        return NULL;
    }
    /* XXXX Fails if we do: 'PyCFuncPtr(lambda x: x)' */
    if (!info || !info->argtypes) {
        PyErr_SetString(PyExc_TypeError,
               "cannot construct instance of this class:"
            " no argtypes");
        return NULL;
    }

    thunk = _ctypes_alloc_callback(st,
                                  callable,
                                  info->argtypes,
                                  info->restype,
                                  info->flags);
    if (!thunk)
        return NULL;

    self = (PyCFuncPtrObject *)generic_pycdata_new(st, type, args, kwds);
    if (self == NULL) {
        Py_DECREF(thunk);
        return NULL;
    }

    self->callable = Py_NewRef(callable);

    self->thunk = thunk;
    *(void **)self->b_ptr = (void *)thunk->pcl_exec;

    Py_INCREF((PyObject *)thunk); /* for KeepRef */
    if (-1 == KeepRef((CDataObject *)self, 0, (PyObject *)thunk)) {
        Py_DECREF((PyObject *)self);
        return NULL;
    }
    return (PyObject *)self;
}


/*
  _byref consumes a refcount to its argument
*/
static PyObject *
_byref(ctypes_state *st, PyObject *obj)
{
    PyCArgObject *parg;

    if (!CDataObject_Check(st, obj)) {
        PyErr_SetString(PyExc_TypeError,
                        "expected CData instance");
        return NULL;
    }

    parg = PyCArgObject_new(st);
    if (parg == NULL) {
        Py_DECREF(obj);
        return NULL;
    }

    parg->tag = "P";
    parg->pffi_type = &ffi_type_pointer;
    parg->obj = obj;
    parg->value.p = ((CDataObject *)obj)->b_ptr;
    return (PyObject *)parg;
}

static PyObject *
_get_arg(int *pindex, PyObject *name, PyObject *defval, PyObject *inargs, PyObject *kwds)
{
    PyObject *v;

    if (*pindex < PyTuple_GET_SIZE(inargs)) {
        PyValue v_v2 = PyTuple_GetValue(inargs, *pindex);
        v = PyValue_IsNull(v_v2) ? NULL : _PyValue_AsObjectStealAt(v_v2, BOX_SITE_TUPLE);
        if (v == NULL) {
            return NULL;
        }
        ++*pindex;
        return v;
    }
    if (kwds && name) {
        PyValue v_v;
        int rc_dict = PyDict_GetValue(kwds, PyValue_FromObjectBorrow(name), &v_v);
        v = NULL;
        if (rc_dict > 0 && (v = _PyValue_AsObjectStealAt(v_v, BOX_SITE_DICT)) == NULL) {
            rc_dict = -1;
        }
        if (rc_dict < 0) {
            return NULL;
        }
        if (v) {
            ++*pindex;
            return v;
        }
    }
    if (defval) {
        return Py_NewRef(defval);
    }
    /* we can't currently emit a better error message */
    if (name)
        PyErr_Format(PyExc_TypeError,
                     "required argument '%S' missing", name);
    else
        PyErr_Format(PyExc_TypeError,
                     "not enough arguments");
    return NULL;
}

/*
 This function implements higher level functionality plus the ability to call
 functions with keyword arguments by looking at parameter flags.  parameter
 flags is a tuple of 1, 2 or 3-tuples.  The first entry in each is an integer
 specifying the direction of the data transfer for this parameter - 'in',
 'out' or 'inout' (zero means the same as 'in').  The second entry is the
 parameter name, and the third is the default value if the parameter is
 missing in the function call.

 This function builds and returns a new tuple 'callargs' which contains the
 parameters to use in the call.  Items on this tuple are copied from the
 'inargs' tuple for 'in' and 'in, out' parameters, and constructed from the
 'argtypes' tuple for 'out' parameters.  It also calculates numretvals which
 is the number of return values for the function, outmask/inoutmask are
 bitmasks containing indexes into the callargs tuple specifying which
 parameters have to be returned.  _build_result builds the return value of the
 function.
*/
static PyObject *
_build_callargs(ctypes_state *st, PyCFuncPtrObject *self, PyObject *argtypes,
                PyObject *inargs, PyObject *kwds,
                int *poutmask, int *pinoutmask, unsigned int *pnumretvals)
{
    PyObject *paramflags = self->paramflags;
    PyObject *callargs;
    PyObject *item = NULL;
    PyObject *name = NULL;
    PyObject *defval = NULL;
    PyObject *argtype = NULL;
    Py_ssize_t i, len;
    int inargs_index = 0;
    /* It's a little bit difficult to determine how many arguments the
    function call requires/accepts.  For simplicity, we count the consumed
    args and compare this to the number of supplied args. */
    Py_ssize_t actual_args;

    *poutmask = 0;
    *pinoutmask = 0;
    *pnumretvals = 0;

    /* Trivial cases, where we either return inargs itself, or a slice of it. */
    if (argtypes == NULL || paramflags == NULL || PyTuple_GET_SIZE(argtypes) == 0) {
#ifdef MS_WIN32
        if (self->index)
            return PyTuple_GetSlice(inargs, 1, PyTuple_GET_SIZE(inargs));
#endif
        return Py_NewRef(inargs);
    }

    len = PyTuple_GET_SIZE(argtypes);
    callargs = PyTuple_New(len); /* the argument tuple we build */
    if (callargs == NULL)
        return NULL;

#ifdef MS_WIN32
    /* For a COM method, skip the first arg */
    if (self->index) {
        inargs_index = 1;
    }
#endif
    for (i = 0; i < len; ++i) {
        PyObject *ob;
        unsigned int flag;

        PyValue item_v2 = PyTuple_GetValue(paramflags, i);
        item = PyValue_IsNull(item_v2) ? NULL : _PyValue_AsObjectStealAt(item_v2, BOX_SITE_TUPLE);
        if (item == NULL) {
            goto error;
        }
        /* This way seems to be ~2 us faster than the PyArg_ParseTuple
           calls below. */
        /* We HAVE already checked that the tuple can be parsed with "i|ZO", so... */
        Py_ssize_t tsize = PyTuple_GET_SIZE(item);
        PyValue flagobj_v = PyTuple_GetValue(item, 0);
        PyObject *flagobj = PyValue_IsNull(flagobj_v) ? NULL : _PyValue_AsObjectStealAt(flagobj_v, BOX_SITE_TUPLE);
        if (flagobj == NULL) {
            goto error;
        }
        flag = _PyValue_AsUnsignedLongMask(PyValue_FromObjectBorrow(flagobj));
        Py_DECREF(flagobj);
        if (tsize > 1) {
            PyValue name_v2 = PyTuple_GetValue(item, 1);
            name = PyValue_IsNull(name_v2) ? NULL : _PyValue_AsObjectStealAt(name_v2, BOX_SITE_TUPLE);
            if (name == NULL) {
                goto error;
            }
        }
        if (tsize > 2) {
            PyValue defval_v = PyTuple_GetValue(item, 2);
            defval = PyValue_IsNull(defval_v) ? NULL : _PyValue_AsObjectStealAt(defval_v, BOX_SITE_TUPLE);
            if (defval == NULL) {
                goto error;
            }
        }

        switch (flag & (PARAMFLAG_FIN | PARAMFLAG_FOUT | PARAMFLAG_FLCID)) {
        case PARAMFLAG_FIN | PARAMFLAG_FLCID:
            /* ['in', 'lcid'] parameter.  Always taken from defval,
             if given, else the integer 0. */
            if (defval == NULL) {
                defval = Py_NewRef(_PyLong_GetZero());
            }
            PyTuple_SET_VALUE(callargs, i, PyValue_PrepareOwned(defval));
            defval = NULL;
            break;
        case (PARAMFLAG_FIN | PARAMFLAG_FOUT):
            *pinoutmask |= (1 << i); /* mark as inout arg */
            (*pnumretvals)++;
            _Py_FALLTHROUGH;
        case 0:
        case PARAMFLAG_FIN:
            /* 'in' parameter.  Copy it from inargs. */
            ob =_get_arg(&inargs_index, name, defval, inargs, kwds);
            if (ob == NULL)
                goto error;
            PyTuple_SET_VALUE(callargs, i, PyValue_PrepareOwned(ob));
            break;
        case PARAMFLAG_FOUT:
            /* XXX Refactor this code into a separate function. */
            /* 'out' parameter.
               argtypes[i] must be a POINTER to a c type.

               Cannot by supplied in inargs, but a defval will be used
               if available.  XXX Should we support getting it from kwds?
            */
            if (defval) {
                /* XXX Using mutable objects as defval will
                   make the function non-threadsafe, unless we
                   copy the object in each invocation */
                PyTuple_SET_VALUE(callargs, i, PyValue_PrepareOwned(defval));
                defval = NULL;
                *poutmask |= (1 << i); /* mark as out arg */
                (*pnumretvals)++;
                break;
            }
            PyValue argtype_v = PyTuple_GetValue(argtypes, i);
            argtype = PyValue_IsNull(argtype_v) ? NULL : _PyValue_AsObjectStealAt(argtype_v, BOX_SITE_TUPLE);
            if (argtype == NULL) {
                goto error;
            }
            ob = argtype;
            StgInfo *info;
            if (PyStgInfo_FromType(st, ob, &info) < 0) {
                goto error;
            }
            if (info == NULL) {
                /* Cannot happen: _validate_paramflags()
                  would not accept such an object */
                PyErr_Format(PyExc_RuntimeError,
                             "NULL stginfo unexpected");
                goto error;
            }
            if (PyUnicode_Check(info->proto)) {
                PyErr_Format(
                    PyExc_TypeError,
                    "%s 'out' parameter must be passed as default value",
                    ((PyTypeObject *)ob)->tp_name);
                goto error;
            }
            if (PyCArrayTypeObject_Check(st, ob)) {
                ob = _PyObject_CallNoArgs(ob);
            }
            else {
                /* Create an instance of the pointed-to type */
                ob = _PyObject_CallNoArgs(info->proto);
            }
            /*
               XXX Is the following correct any longer?
               We must not pass a byref() to the array then but
               the array instance itself. Then, we cannot retrieve
               the result from the PyCArgObject.
            */
            if (ob == NULL)
                goto error;
            /* The .from_param call that will occur later will pass this
               as a byref parameter. */
            PyTuple_SET_VALUE(callargs, i, PyValue_PrepareOwned(ob));
            *poutmask |= (1 << i); /* mark as out arg */
            (*pnumretvals)++;
            break;
        default:
            PyErr_Format(PyExc_ValueError,
                         "paramflag %u not yet implemented", flag);
            goto error;
            break;
        }
        Py_CLEAR(item);
        Py_CLEAR(name);
        Py_CLEAR(defval);
        Py_CLEAR(argtype);
    }

    /* We have counted the arguments we have consumed in 'inargs_index'.  This
       must be the same as len(inargs) + len(kwds), otherwise we have
       either too much or not enough arguments. */

    actual_args = PyTuple_GET_SIZE(inargs) + (kwds ? PyDict_GET_SIZE(kwds) : 0);
    if (actual_args != inargs_index) {
        /* When we have default values or named parameters, this error
           message is misleading.  See unittests/test_paramflags.py
         */
        PyErr_Format(PyExc_TypeError,
                     "call takes exactly %d arguments (%zd given)",
                     inargs_index, actual_args);
        goto error;
    }

    /* outmask is a bitmask containing indexes into callargs.  Items at
       these indexes contain values to return.
     */
    return callargs;
  error:
    Py_XDECREF(item);
    Py_XDECREF(name);
    Py_XDECREF(defval);
    Py_XDECREF(argtype);
    Py_DECREF(callargs);
    return NULL;
}

/* See also:
   http://msdn.microsoft.com/library/en-us/com/html/769127a1-1a14-4ed4-9d38-7cf3e571b661.asp
*/
/*
  Build return value of a function.

  Consumes the refcount on result and callargs.
*/
static PyObject *
_build_result(PyObject *result, PyObject *callargs,
              int outmask, int inoutmask, unsigned int numretvals)
{
    unsigned int i, index;
    int bit;
    PyObject *tup = NULL;

    if (callargs == NULL)
        return result;
    if (result == NULL || numretvals == 0) {
        Py_DECREF(callargs);
        return result;
    }
    Py_DECREF(result);

    /* tup will not be allocated if numretvals == 1 */
    /* allocate tuple to hold the result */
    if (numretvals > 1) {
        tup = PyTuple_New(numretvals);
        if (tup == NULL) {
            Py_DECREF(callargs);
            return NULL;
        }
    }

    index = 0;
    for (bit = 1, i = 0; i < 32; ++i, bit <<= 1) {
        PyObject *v;
        if (bit & inoutmask) {
            PyValue v_v3 = PyTuple_GetValue(callargs, i);
            v = PyValue_IsNull(v_v3) ? NULL : _PyValue_AsObjectStealAt(v_v3, BOX_SITE_TUPLE);
            if (v == NULL) {
                Py_XDECREF(tup);
                Py_DECREF(callargs);
                return NULL;
            }
            if (numretvals == 1) {
                Py_DECREF(callargs);
                return v;
            }
            PyTuple_SET_VALUE(tup, index, PyValue_PrepareOwned(v));
            index++;
        } else if (bit & outmask) {

            PyValue outarg_v = PyTuple_GetValue(callargs, i);
            PyObject *outarg = PyValue_IsNull(outarg_v) ? NULL : _PyValue_AsObjectStealAt(outarg_v, BOX_SITE_TUPLE);
            if (outarg == NULL) {
                Py_XDECREF(tup);
                Py_DECREF(callargs);
                return NULL;
            }
            v = PyObject_CallMethodNoArgs(outarg, &_Py_ID(__ctypes_from_outparam__));
            Py_DECREF(outarg);
            if (v == NULL || numretvals == 1) {
                Py_XDECREF(tup);
                Py_DECREF(callargs);
                return v;
            }
            PyTuple_SET_VALUE(tup, index, PyValue_PrepareOwned(v));
            index++;
        }
        if (index == numretvals)
            break;
    }

    Py_DECREF(callargs);
    return tup;
}

static PyObject *
PyCFuncPtr_call(PyObject *op, PyObject *inargs, PyObject *kwds)
{
    PyObject *result = NULL;
    PyObject *callargs = NULL;
    PyObject *ret = NULL;
#ifdef MS_WIN32
    IUnknown *piunk = NULL;
#endif
    void *pProc = NULL;
    PyCFuncPtrObject *self = _PyCFuncPtrObject_CAST(op);

    int inoutmask;
    int outmask;
    unsigned int numretvals;

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *info;
    if (PyStgInfo_FromObject(st, op, &info) < 0) {
        return NULL;
    }
    assert(info); /* Cannot be NULL for PyCFuncPtrObject instances */

    PyObject *restype = atomic_xgetref(op, &self->restype);
    if (restype == NULL) {
        restype = Py_XNewRef(info->restype);
    }
    PyObject *converters = atomic_xgetref(op, &self->converters);
    if (converters == NULL) {
        converters = Py_XNewRef(info->converters);
    }
    PyObject *checker = atomic_xgetref(op, &self->checker);
    if (checker == NULL) {
        checker = Py_XNewRef(info->checker);
    }
    PyObject *argtypes = atomic_xgetref(op, &self->argtypes);
    if (argtypes == NULL) {
        argtypes = Py_XNewRef(info->argtypes);
    }
    /* later, we probably want to have an errcheck field in stginfo */
    PyObject *errcheck = atomic_xgetref(op, &self->errcheck);

    pProc = *(void **)self->b_ptr;
#ifdef MS_WIN32
    if (self->index) {
        /* It's a COM method */
        CDataObject *this;
        PyValue item_v3 = PyTuple_GetValue(inargs, 0);
        this = (CDataObject *)(PyValue_IsNull(item_v3) ? NULL : _PyValue_AsObjectStealAt(item_v3, BOX_SITE_TUPLE));
        if (!this) {
            PyErr_SetString(PyExc_ValueError,
                            "native com method call without 'this' parameter");
            goto finally;
        }
        if (!CDataObject_Check(st, this)) {
            Py_DECREF(this);
            PyErr_SetString(PyExc_TypeError,
                            "Expected a COM this pointer as first argument");
            goto finally;
        }
        /* there should be more checks? No, in Python */
        /* First arg is a pointer to an interface instance */
        if (!this->b_ptr || *(void **)this->b_ptr == NULL) {
            Py_DECREF(this);
            PyErr_SetString(PyExc_ValueError,
                            "NULL COM pointer access");
            goto finally;
        }
        piunk = *(IUnknown **)this->b_ptr;
        /* inargs keeps the object, and so piunk, alive for the call. */
        Py_DECREF(this);
        if (NULL == piunk->lpVtbl) {
            PyErr_SetString(PyExc_ValueError,
                            "COM method call without VTable");
            goto finally;
        }
        pProc = ((void **)piunk->lpVtbl)[self->index - 0x1000];
    }
#endif
    callargs = _build_callargs(st, self, argtypes,
                               inargs, kwds,
                               &outmask, &inoutmask, &numretvals);
    if (callargs == NULL) {
        goto finally;
    }

    if (converters) {
        int required = Py_SAFE_DOWNCAST(PyTuple_GET_SIZE(converters),
                                        Py_ssize_t, int);
        int actual = Py_SAFE_DOWNCAST(PyTuple_GET_SIZE(callargs),
                                      Py_ssize_t, int);

        if ((info->flags & FUNCFLAG_CDECL) == FUNCFLAG_CDECL) {
            /* For cdecl functions, we allow more actual arguments
               than the length of the argtypes tuple.
            */
            if (required > actual) {
                Py_DECREF(callargs);
                PyErr_Format(PyExc_TypeError,
              "this function takes at least %d argument%s (%d given)",
                                 required,
                                 required == 1 ? "" : "s",
                                 actual);
                goto finally;
            }
        } else if (required != actual) {
            Py_DECREF(callargs);
            PyErr_Format(PyExc_TypeError,
                 "this function takes %d argument%s (%d given)",
                     required,
                     required == 1 ? "" : "s",
                     actual);
            goto finally;
        }
    }

    result = _ctypes_callproc(st,
                       pProc,
                       callargs,
#ifdef MS_WIN32
                       piunk,
                       self->iid,
#endif
                       info->flags,
                       converters,
                       restype,
                       checker);
/* The 'errcheck' protocol */
    if (result != NULL && errcheck) {
        PyObject *v = PyObject_CallFunctionObjArgs(errcheck,
                                                   result,
                                                   self,
                                                   callargs,
                                                   NULL);
        /* If the errcheck function failed, return NULL.
           If the errcheck function returned callargs unchanged,
           continue normal processing.
           If the errcheck function returned something else,
           use that as result.
        */
        if (v == NULL || v != callargs) {
            Py_DECREF(result);
            Py_DECREF(callargs);
            ret = v;
            goto finally;
        }
        Py_DECREF(v);
    }
    ret = _build_result(result, callargs, outmask, inoutmask, numretvals);
finally:
    Py_XDECREF(restype);
    Py_XDECREF(converters);
    Py_XDECREF(checker);
    Py_XDECREF(argtypes);
    Py_XDECREF(errcheck);
    return ret;
}

static int
PyCFuncPtr_traverse(PyObject *op, visitproc visit, void *arg)
{
    PyCFuncPtrObject *self = _PyCFuncPtrObject_CAST(op);
    Py_VISIT(self->callable);
    Py_VISIT(self->restype);
    Py_VISIT(self->checker);
    Py_VISIT(self->errcheck);
    Py_VISIT(self->argtypes);
    Py_VISIT(self->converters);
    Py_VISIT(self->paramflags);
    Py_VISIT(self->thunk);
    return PyCData_traverse(op, visit, arg);
}

static int
PyCFuncPtr_clear(PyObject *op)
{
    PyCFuncPtrObject *self = _PyCFuncPtrObject_CAST(op);
    Py_CLEAR(self->callable);
    Py_CLEAR(self->restype);
    Py_CLEAR(self->checker);
    Py_CLEAR(self->errcheck);
    Py_CLEAR(self->argtypes);
    Py_CLEAR(self->converters);
    Py_CLEAR(self->paramflags);
    Py_CLEAR(self->thunk);
    return PyCData_clear(op);
}

static void
PyCFuncPtr_dealloc(PyObject *self)
{
    PyObject_GC_UnTrack(self);
    (void)PyCFuncPtr_clear(self);
    PyTypeObject *type = Py_TYPE(self);
    type->tp_free(self);
    Py_DECREF(type);
}

static PyObject *
PyCFuncPtr_repr(PyObject *op)
{
    PyCFuncPtrObject *self = _PyCFuncPtrObject_CAST(op);
#ifdef MS_WIN32
    if (self->index)
        return PyUnicode_FromFormat("<COM method offset %d: %s at %p>",
                                   self->index - 0x1000,
                                   Py_TYPE(self)->tp_name,
                                   self);
#endif
    return PyUnicode_FromFormat("<%s object at %p>",
                               Py_TYPE(self)->tp_name,
                               self);
}

static int
PyCFuncPtr_bool(PyObject *op)
{
    PyCFuncPtrObject *self = _PyCFuncPtrObject_CAST(op);
    return ((*(void **)self->b_ptr != NULL)
#ifdef MS_WIN32
        || (self->index != 0)
#endif
        );
}

static PyType_Slot pycfuncptr_slots[] = {
    {Py_tp_dealloc, PyCFuncPtr_dealloc},
    {Py_tp_repr, PyCFuncPtr_repr},
    {Py_tp_call, PyCFuncPtr_call},
    {Py_tp_doc, PyDoc_STR("Function Pointer")},
    {Py_tp_traverse, PyCFuncPtr_traverse},
    {Py_tp_clear, PyCFuncPtr_clear},
    {Py_tp_getset, PyCFuncPtr_getsets},
    {Py_tp_new, PyCFuncPtr_new},
    {Py_bf_getbuffer, PyCData_NewGetBuffer},
    {Py_nb_bool, PyCFuncPtr_bool},
    {0, NULL},
};

static PyType_Spec pycfuncptr_spec = {
    .name = "_ctypes.CFuncPtr",
    .basicsize = sizeof(PyCFuncPtrObject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycfuncptr_slots,
};

/*****************************************************************/
/*
  Struct_Type
*/
/*
  This function is called to initialize a Structure or Union with positional
  arguments. It calls itself recursively for all Structure or Union base
  classes, then retrieves the _fields_ member to associate the argument
  position with the correct field name.

  Returns -1 on error, or the index of next argument on success.
 */
static Py_ssize_t
_init_pos_args(PyObject *self, PyTypeObject *type,
               PyObject *args, PyObject *kwds,
               Py_ssize_t index)
{
    PyObject *fields;
    Py_ssize_t i;

    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    StgInfo *baseinfo;
    if (PyStgInfo_FromType(st, (PyObject *)type->tp_base, &baseinfo) < 0) {
        return -1;
    }
    if (baseinfo) {
        index = _init_pos_args(self, type->tp_base,
                               args, kwds,
                               index);
        if (index == -1)
            return -1;
    }

    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)type, &info) < 0) {
        return -1;
    }
    assert(info);

    PyObject *attrdict = PyType_GetDict(type);
    assert(attrdict);

    PyValue fields_v;
    int found = PyDict_GetValue(attrdict, PyValue_FromObjectBorrow(&_Py_ID(_fields_)), &fields_v);
    fields = NULL;
    if (found > 0 && (fields = _PyValue_AsObjectStealAt(fields_v, BOX_SITE_DICT)) == NULL) {
        found = -1;
    }
    Py_CLEAR(attrdict);
    if (found < 0) {
        return -1;
    }
    if (found == 0) {
        return index;
    }

    for (i = index;
         i < info->length && i < PyTuple_GET_SIZE(args);
         ++i) {
        PyValue pair_v = _PyValue_SequenceGetItem(PyValue_FromObjectBorrow(fields), i - index);
        PyObject *pair = PyValue_IsNull(pair_v) ? NULL : _PyValue_AsObjectStealAt(pair_v, BOX_SITE_SEQUENCE);
        PyObject *name, *val;
        int res;
        if (!pair) {
            Py_DECREF(fields);
            return -1;
        }
        PyValue name_v3 = _PyValue_SequenceGetItem(PyValue_FromObjectBorrow(pair), 0);
        name = PyValue_IsNull(name_v3) ? NULL : _PyValue_AsObjectStealAt(name_v3, BOX_SITE_SEQUENCE);
        if (!name) {
            Py_DECREF(pair);
            Py_DECREF(fields);
            return -1;
        }
        PyValue val_v = PyTuple_GetValue(args, i);
        val = PyValue_IsNull(val_v) ? NULL : _PyValue_AsObjectStealAt(val_v, BOX_SITE_TUPLE);
        if (val == NULL) {
            Py_DECREF(pair);
            Py_DECREF(name);
            Py_DECREF(fields);
            return -1;
        }
        if (kwds) {
            res = PyDict_ContainsValue(kwds, PyValue_FromObjectBorrow(name));
            if (res != 0) {
                if (res > 0) {
                    PyErr_Format(PyExc_TypeError,
                                 "duplicate values for field %R",
                                 name);
                }
                Py_DECREF(pair);
                Py_DECREF(name);
                Py_DECREF(val);
                Py_DECREF(fields);
                return -1;
            }
        }

        res = _PyValue_SetAttr(PyValue_FromObjectBorrow(self), name, PyValue_FromObjectBorrow(val));
        Py_DECREF(pair);
        Py_DECREF(name);
        Py_DECREF(val);
        if (res == -1) {
            Py_DECREF(fields);
            return -1;
        }
    }
    Py_DECREF(fields);
    return info->length;
}

static int
Struct_init(PyObject *self, PyObject *args, PyObject *kwds)
{
/* Optimization possible: Store the attribute names _fields_[x][0]
 * in C accessible fields somewhere ?
 */
    if (!PyTuple_Check(args)) {
        PyErr_SetString(PyExc_TypeError,
                        "args not a tuple?");
        return -1;
    }
    if (PyTuple_GET_SIZE(args)) {
        Py_ssize_t res = _init_pos_args(self, Py_TYPE(self),
                                        args, kwds, 0);
        if (res == -1)
            return -1;
        if (res < PyTuple_GET_SIZE(args)) {
            PyErr_SetString(PyExc_TypeError,
                            "too many initializers");
            return -1;
        }
    }

    if (kwds) {
        PyValue keyvalue, value;
        Py_ssize_t pos = 0;
        int rc;
        while ((rc = PyDict_NextValue(kwds, &pos, &keyvalue, &value)) > 0) {
            PyObject *key = _PyValue_AsObjectAt(keyvalue, BOX_SITE_DICT);
            PyValue_CLOSE(keyvalue);
            if (key == NULL) {
                PyValue_CLOSE(value);
                return -1;
            }
            int err = _PyValue_SetAttr(PyValue_FromObjectBorrow(self), key, value);
            Py_DECREF(key);
            PyValue_CLOSE(value);
            if (err == -1)
                return -1;
        }
        if (rc < 0)
            return -1;
    }
    return 0;
}

static PyType_Slot pycstruct_slots[] = {
    {Py_tp_doc, PyDoc_STR("Structure base class")},
    {Py_tp_init, Struct_init},
    {Py_tp_new, GenericPyCData_new},
    {Py_bf_getbuffer, PyCData_NewGetBuffer},
    {0, NULL},
};

static PyType_Spec pycstruct_spec = {
    .name = "_ctypes.Structure",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycstruct_slots,
};

static PyType_Slot pycunion_slots[] = {
    {Py_tp_doc, PyDoc_STR("Union base class")},
    {Py_tp_init, Struct_init},
    {Py_tp_new, GenericPyCData_new},
    {Py_bf_getbuffer, PyCData_NewGetBuffer},
    {0, NULL},
};

static PyType_Spec pycunion_spec = {
    .name = "_ctypes.Union",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycunion_slots,
};


/******************************************************************/
/*
  PyCArray_Type
*/

/*[clinic input]
class _ctypes.Array "PyObject *" "clinic_state()->PyCArray_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=b2d780e2e2dc6e8a]*/

static int
Array_init(PyObject *self, PyObject *args, PyObject *kw)
{
    Py_ssize_t i;
    Py_ssize_t n;

    if (!PyTuple_Check(args)) {
        PyErr_SetString(PyExc_TypeError,
                        "args not a tuple?");
        return -1;
    }
    n = PyTuple_GET_SIZE(args);

    /* Optimization: If the type doesn't override __setitem__, we can store the
     * items directly (see gh-72113). */
    PyMappingMethods *mp = Py_TYPE(self)->tp_as_mapping;
    if (mp != NULL && mp->mp_ass_subscript == Array_ass_subscript) {
        int result = 0;
        Py_BEGIN_CRITICAL_SECTION(self);
        for (i = 0; result >= 0 && i < n; ++i) {
            PyValue v_v4 = PyTuple_GetValue(args, i);
            PyObject *v = PyValue_IsNull(v_v4) ? NULL : _PyValue_AsObjectStealAt(v_v4, BOX_SITE_TUPLE);
            if (v == NULL) {
                result = -1;
                break;
            }
            result = Array_ass_item_impl(self, i, v);
            Py_DECREF(v);
        }
        Py_END_CRITICAL_SECTION();
        return result;
    }

    for (i = 0; i < n; ++i) {
        PyObject *v;
        PyValue v_v5 = PyTuple_GetValue(args, i);
        v = PyValue_IsNull(v_v5) ? NULL : _PyValue_AsObjectStealAt(v_v5, BOX_SITE_TUPLE);
        if (v == NULL)
            return -1;
        int err = _PyValue_SequenceSetItem(PyValue_FromObjectBorrow(self), i, PyValue_FromObjectBorrow(v));
        Py_DECREF(v);
        if (err == -1)
            return -1;
    }
    return 0;
}

/*[clinic input]
@critical_section
_ctypes.Array.__getitem__ as Array_item
    myself: self
    index: Py_ssize_t
    /
[clinic start generated code]*/

static PyObject *
Array_item_impl(PyObject *myself, Py_ssize_t index)
/*[clinic end generated code: output=d038162d727d7d9b input=68fa9889c77bb8c9]*/
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(myself);

    CDataObject *self = _CDataObject_CAST(myself);
    Py_ssize_t offset, size;

    if (index < 0 || index >= self->b_length) {
        PyErr_SetString(PyExc_IndexError,
                        "invalid index");
        return NULL;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, myself, &stginfo) < 0) {
        return NULL;
    }

    /* Would it be clearer if we got the item size from
       stginfo->proto's stginfo?
    */
    size = stginfo->size / stginfo->length;
    offset = index * size;

    return PyCData_get(st, stginfo->proto, stginfo->getfunc, myself,
                       index, size, self->b_ptr + offset);
}

/*[clinic input]
@critical_section
_ctypes.Array.__getitem__ as Array_subscript
    myself: self
    item: object
    /
[clinic start generated code]*/

static PyObject *
Array_subscript_impl(PyObject *myself, PyObject *item)
/*[clinic end generated code: output=5c88d612ad5c8a1a input=510935495a857cac]*/
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(myself);

    CDataObject *self = _CDataObject_CAST(myself);

    if (PyIndex_Check(item)) {
        Py_ssize_t i = _PyValue_AsSsize_t(PyValue_FromObjectBorrow(item), PyExc_IndexError);

        if (i == -1 && PyErr_Occurred())
            return NULL;
        if (i < 0)
            i += self->b_length;
        return Array_item_impl(myself, i);
    }
    else if (PySlice_Check(item)) {
        PyObject *proto;
        PyObject *np;
        Py_ssize_t start, stop, step, slicelen, i;
        size_t cur;

        if (PySlice_Unpack(item, &start, &stop, &step) < 0) {
            return NULL;
        }
        slicelen = PySlice_AdjustIndices(self->b_length, &start, &stop, step);

        ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
        StgInfo *stginfo;
        if (PyStgInfo_FromObject(st, myself, &stginfo) < 0) {
            return NULL;
        }
        assert(stginfo); /* Cannot be NULL for array object instances */
        proto = stginfo->proto;
        StgInfo *iteminfo;
        if (PyStgInfo_FromType(st, proto, &iteminfo) < 0) {
            return NULL;
        }
        assert(iteminfo); /* proto is the item type of the array, a
                             ctypes type, so this cannot be NULL */

        if (iteminfo->getfunc == _ctypes_get_fielddesc("c")->getfunc) {
            char *ptr = (char *)self->b_ptr;
            char *dest;

            if (slicelen <= 0)
                return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
            if (step == 1) {
                PyObject *res;
                res = PyBytes_FromStringAndSize(ptr + start,
                                                slicelen);
                return res;
            }
            dest = (char *)PyMem_Malloc(slicelen);

            if (dest == NULL)
                return PyErr_NoMemory();

            for (cur = start, i = 0; i < slicelen;
                 cur += step, i++) {
                dest[i] = ptr[cur];
            }

            np = PyBytes_FromStringAndSize(dest, slicelen);
            PyMem_Free(dest);
            return np;
        }
        if (iteminfo->getfunc == _ctypes_get_fielddesc("u")->getfunc) {
            wchar_t *ptr = (wchar_t *)self->b_ptr;
            wchar_t *dest;

            if (slicelen <= 0)
                return Py_GetConstant(Py_CONSTANT_EMPTY_STR);
            if (step == 1) {
                PyObject *res;
                res = PyUnicode_FromWideChar(ptr + start,
                                                       slicelen);
                return res;
            }

            dest = PyMem_New(wchar_t, slicelen);
            if (dest == NULL) {
                PyErr_NoMemory();
                return NULL;
            }

            for (cur = start, i = 0; i < slicelen;
                 cur += step, i++) {
                dest[i] = ptr[cur];
            }

            np = PyUnicode_FromWideChar(dest, slicelen);
            PyMem_Free(dest);
            return np;
        }

        np = PyList_New(slicelen);
        if (np == NULL)
            return NULL;

        for (cur = start, i = 0; i < slicelen;
             cur += step, i++) {
            PyObject *v = Array_item_impl(myself, cur);
            if (v == NULL) {
                Py_DECREF(np);
                return NULL;
            }
            PyList_SET_VALUE(np, i, PyValue_PrepareOwned(v));
        }
        return np;
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "indices must be integers");
        return NULL;
    }
}


/*[clinic input]
@critical_section
_ctypes.Array.__setitem__ as Array_ass_item

    myself: self
    index: Py_ssize_t
    value: object
    /
[clinic start generated code]*/

static int
Array_ass_item_impl(PyObject *myself, Py_ssize_t index, PyObject *value)
/*[clinic end generated code: output=8fb1fd51b5b45da8 input=8b6ddb53d6377b96]*/
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(myself);

    CDataObject *self = _CDataObject_CAST(myself);
    Py_ssize_t size, offset;
    char *ptr;

    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError,
                        "Array does not support item deletion");
        return -1;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, myself, &stginfo) < 0) {
        return -1;
    }
    assert(stginfo); /* Cannot be NULL for array object instances */

    if (index < 0 || index >= stginfo->length) {
        PyErr_SetString(PyExc_IndexError,
                        "invalid index");
        return -1;
    }
    size = stginfo->size / stginfo->length;
    offset = index * size;
    ptr = self->b_ptr + offset;

    return PyCData_set(st, myself, stginfo->proto, stginfo->setfunc, value,
                       index, size, ptr);
}

/*[clinic input]
@critical_section
_ctypes.Array.__setitem__ as Array_ass_subscript

    myself: self
    item: object
    value: object
    /
[clinic start generated code]*/

static int
Array_ass_subscript_impl(PyObject *myself, PyObject *item, PyObject *value)
/*[clinic end generated code: output=cb9a138e4e40c5ac input=4b7aedebbb357853]*/
{
    CDataObject *self = _CDataObject_CAST(myself);

    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError,
                        "Array does not support item deletion");
        return -1;
    }

    if (PyIndex_Check(item)) {
        Py_ssize_t i = _PyValue_AsSsize_t(PyValue_FromObjectBorrow(item), PyExc_IndexError);

        if (i == -1 && PyErr_Occurred())
            return -1;
        if (i < 0)
            i += self->b_length;
        return Array_ass_item_impl(myself, i, value);
    }
    else if (PySlice_Check(item)) {
        Py_ssize_t start, stop, step, slicelen, otherlen, i;
        size_t cur;

        if (PySlice_Unpack(item, &start, &stop, &step) < 0) {
            return -1;
        }
        slicelen = PySlice_AdjustIndices(self->b_length, &start, &stop, step);
        if ((step < 0 && start < stop) ||
            (step > 0 && start > stop))
            stop = start;

        otherlen = _PyValue_SequenceSize(PyValue_FromObjectBorrow(value));
        if (otherlen != slicelen) {
            PyErr_SetString(PyExc_ValueError,
                "Can only assign sequence of same size");
            return -1;
        }
        for (cur = start, i = 0; i < otherlen; cur += step, i++) {
            PyValue item_v4 = _PyValue_SequenceGetItem(PyValue_FromObjectBorrow(value), i);
            PyObject *item = PyValue_IsNull(item_v4) ? NULL : _PyValue_AsObjectStealAt(item_v4, BOX_SITE_SEQUENCE);
            int result;
            if (item == NULL)
                return -1;
            result = Array_ass_item_impl(myself, cur, item);
            Py_DECREF(item);
            if (result == -1)
                return -1;
        }
        return 0;
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "indices must be integer");
        return -1;
    }
}

static Py_ssize_t
Array_length(PyObject *myself)
{
    CDataObject *self = _CDataObject_CAST(myself);
    return self->b_length;
}

static PyMethodDef Array_methods[] = {
    {"__class_getitem__",    Py_GenericAlias,
    METH_O|METH_CLASS,       PyDoc_STR("Arrays are generic over the type of their elements")},
    { NULL, NULL }
};

PyDoc_STRVAR(array_doc,
"Abstract base class for arrays.\n"
"\n"
"The recommended way to create concrete array types is by multiplying any\n"
"ctypes data type with a non-negative integer. Alternatively, you can subclass\n"
"this type and define _length_ and _type_ class variables. Array elements can\n"
"be read and written using standard subscript and slice accesses for slice\n"
"reads, the resulting object is not itself an Array."
);

static PyType_Slot pycarray_slots[] = {
    {Py_tp_doc, (char*)array_doc},
    {Py_tp_methods, Array_methods},
    {Py_tp_init, Array_init},
    {Py_tp_new, GenericPyCData_new},
    {Py_bf_getbuffer, PyCData_NewGetBuffer},
    {Py_sq_length, Array_length},
    {Py_sq_item, Array_item},
    {Py_sq_ass_item, Array_ass_item},
    {Py_mp_length, Array_length},
    {Py_mp_subscript, Array_subscript},
    {Py_mp_ass_subscript, Array_ass_subscript},
    {0, NULL},
};

static PyType_Spec pycarray_spec = {
    .name = "_ctypes.Array",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycarray_slots,
};

PyObject *
PyCArrayType_from_ctype(ctypes_state *st, PyObject *itemtype, Py_ssize_t length)
{
    PyObject *key;
    char name[256];
    PyObject *len;

    assert(st->array_cache != NULL);
    len = PyLong_FromSsize_t(length);
    if (len == NULL)
        return NULL;
    key = _PyTuple_FromPairTakeValue(PyValue_DUP(PyValue_FromObjectBorrow(itemtype)), PyValue_PrepareOwned(len));
    if (!key)
        return NULL;

    PyObject *result;
    if (_PyDict_GetItemProxy(st->array_cache, key, &result) != 0) {
        // found or error
        Py_DECREF(key);
        return result;
    }
    // not found
    if (!PyType_Check(itemtype)) {
        PyErr_SetString(PyExc_TypeError,
                        "Expected a type object");
        Py_DECREF(key);
        return NULL;
    }
#ifdef MS_WIN64
    sprintf(name, "%.200s_Array_%Id",
        ((PyTypeObject *)itemtype)->tp_name, length);
#else
    sprintf(name, "%.200s_Array_%ld",
        ((PyTypeObject *)itemtype)->tp_name, (long)length);
#endif
    result = PyObject_CallFunction((PyObject *)st->PyCArrayType_Type,
                                   "s(O){s:n,s:O}",
                                   name,
                                   st->PyCArray_Type,
                                   "_length_",
                                   length,
                                   "_type_",
                                   itemtype
        );
    if (result == NULL) {
        Py_DECREF(key);
        return NULL;
    }
    if (PyDict_SetItemProxy(st, st->array_cache, key, result) < 0) {
        Py_DECREF(key);
        Py_DECREF(result);
        return NULL;
    }
    Py_DECREF(key);
    return result;
}


/******************************************************************/
/*
  Simple_Type
*/

/*[clinic input]
class _ctypes.Simple "CDataObject *" "clinic_state()->Simple_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=e0493451fecf8cd4]*/

/*[clinic input]
@critical_section
@setter
_ctypes.Simple.value
[clinic start generated code]*/

static int
_ctypes_Simple_value_set_impl(CDataObject *self, PyObject *value)
/*[clinic end generated code: output=f267186118939863 input=977af9dc9e71e857]*/
{
    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *info;
    if (PyStgInfo_FromObject(st, (PyObject *)self, &info) < 0) {
        return -1;
    }
    assert(info); /* Cannot be NULL for CDataObject instances */
    assert(info->setfunc);

    return ctypes_setfunc_and_keepref(st, self, info->setfunc, value, 0,
                                      info->size, self->b_ptr);
}


static int
Simple_init(PyObject *self, PyObject *args, PyObject *kw)
{
    PyObject *value = NULL;
    if (!PyArg_UnpackTuple(args, "__init__", 0, 1, &value))
        return -1;
    if (value)
        return _ctypes_Simple_value_set(self, value, NULL);
    return 0;
}


/*[clinic input]
@critical_section
@getter
_ctypes.Simple.value
[clinic start generated code]*/

static PyObject *
_ctypes_Simple_value_get_impl(CDataObject *self)
/*[clinic end generated code: output=ce5a26570830a243 input=3ed3f735cec89282]*/
{
    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *info;
    if (PyStgInfo_FromObject(st, (PyObject *)self, &info) < 0) {
        return NULL;
    }
    assert(info); /* Cannot be NULL for CDataObject instances */
    assert(info->getfunc);
    PyObject *res;
    res = info->getfunc(self->b_ptr, info->size);
    return res;
}

static PyGetSetDef Simple_getsets[] = {
    _CTYPES_SIMPLE_VALUE_GETSETDEF
    { NULL, NULL }
};

/*[clinic input]
_ctypes.Simple.__ctypes_from_outparam__ as Simple_from_outparm

    self: self
    cls: defining_class
    /
[clinic start generated code]*/

static PyValue
Simple_from_outparm_impl(PyObject *self, PyTypeObject *cls)
/*[clinic end generated code: output=19eb3a8e5d477a2c input=0f362803fb4629d5]*/
{
    ctypes_state *st = get_module_state_by_class(cls);
    if (_ctypes_simple_instance(st, (PyObject *)Py_TYPE(self))) {
        return PyValue_DUP(PyValue_FromObjectBorrow(self));
    }
    /* call stginfo->getfunc */
    return _PyValue_FromObjectResult(_ctypes_Simple_value_get(self, NULL));
}

static PyMethodDef Simple_methods[] = {
    SIMPLE_FROM_OUTPARM_METHODDEF
    { NULL, NULL },
};

/*[clinic input]
@critical_section
_ctypes.Simple.__bool__ as Simple_bool
[clinic start generated code]*/

static int
Simple_bool_impl(CDataObject *self)
/*[clinic end generated code: output=c4466ece6a99fe8b input=326a1c8b24d8918e]*/
{
    return memcmp(self->b_ptr, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", self->b_size);
}

/* "%s(%s)" % (self.__class__.__name__, self.value) */
static PyObject *
Simple_repr(PyObject *self)
{
    PyObject *val, *result;
    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));

    if (Py_TYPE(self)->tp_base != st->Simple_Type) {
        return PyUnicode_FromFormat("<%s object at %p>",
                                   Py_TYPE(self)->tp_name, self);
    }

    val = _ctypes_Simple_value_get(self, NULL);
    if (val == NULL)
        return NULL;

    result = PyUnicode_FromFormat("%s(%R)",
                                  Py_TYPE(self)->tp_name, val);
    Py_DECREF(val);
    return result;
}

static PyType_Slot pycsimple_slots[] = {
    {Py_tp_repr, &Simple_repr},
    {Py_tp_doc, PyDoc_STR("This non-public class is the base class of all "
                          "fundamental ctypes data types.\n"
                          "It contains the common attributes of the fundamental "
                          "ctypes data types.\n"
                          "_SimpleCData is a subclass of _CData, so it inherits "
                          "their methods and attributes.")},
    {Py_tp_methods, Simple_methods},
    {Py_tp_getset, Simple_getsets},
    {Py_tp_init, Simple_init},
    {Py_tp_new, GenericPyCData_new},
    {Py_bf_getbuffer, PyCData_NewGetBuffer},
    {Py_nb_bool, Simple_bool},
    {0, NULL},
};

static PyType_Spec pycsimple_spec = {
    .name = "_ctypes._SimpleCData",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycsimple_slots,
};


/******************************************************************/
/*
  PyCPointer_Type
*/
/*[clinic input]
class _ctypes._Pointer "PyObject *" "clinic_state()->PyCPointer_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=452695db70aa7c3e]*/

/*[clinic input]
@critical_section
_ctypes._Pointer.__getitem__ as Pointer_item
    myself: self
    index: Py_ssize_t
    /
[clinic start generated code]*/

static PyObject *
Pointer_item_impl(PyObject *myself, Py_ssize_t index)
/*[clinic end generated code: output=4ae9d566e8038853 input=17943427cd04ed08]*/
{
    CDataObject *self = _CDataObject_CAST(myself);
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    Py_ssize_t size;
    Py_ssize_t offset;
    PyObject *proto;
    void *deref = *(void **)self->b_ptr;

    if (deref == NULL) {
        PyErr_SetString(PyExc_ValueError,
                        "NULL pointer access");
        return NULL;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(myself)));
    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, myself, &stginfo) < 0) {
        return NULL;
    }
    assert(stginfo); /* Cannot be NULL for pointer object instances */

    proto = stginfo->proto;
    assert(proto);

    StgInfo *iteminfo;
    if (PyStgInfo_FromType(st, proto, &iteminfo) < 0) {
        return NULL;
    }
    assert(iteminfo); /* proto is the item type of the pointer, a ctypes
                         type, so this cannot be NULL */

    size = iteminfo->size;
    offset = index * iteminfo->size;

    return PyCData_get(st, proto, stginfo->getfunc, myself,
                       index, size, (char *)((char *)deref + offset));
}

/*[clinic input]
@critical_section
_ctypes._Pointer.__setitem__ as Pointer_ass_item

    myself: self
    index: Py_ssize_t
    value: object
    /
[clinic start generated code]*/

static int
Pointer_ass_item_impl(PyObject *myself, Py_ssize_t index, PyObject *value)
/*[clinic end generated code: output=4503430bd55b6c69 input=344ad19b3094558c]*/
{
    CDataObject *self = _CDataObject_CAST(myself);
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    Py_ssize_t size;
    Py_ssize_t offset;
    PyObject *proto;

    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError,
                        "Pointer does not support item deletion");
        return -1;
    }

    void *deref = *(void **)self->b_ptr;
    if (deref == NULL) {
        PyErr_SetString(PyExc_ValueError,
                        "NULL pointer access");
        return -1;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(myself)));
    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, myself, &stginfo) < 0) {
        return -1;
    }
    assert(stginfo); /* Cannot be NULL for pointer instances */

    proto = stginfo->proto;
    assert(proto);

    StgInfo *iteminfo;
    if (PyStgInfo_FromType(st, proto, &iteminfo) < 0) {
        return -1;
    }
    assert(iteminfo); /* Cannot be NULL because the itemtype of a pointer
                         is always a ctypes type */

    size = iteminfo->size;
    offset = index * iteminfo->size;

    return PyCData_set(st, myself, proto, stginfo->setfunc, value,
                       index, size, ((char *)deref + offset));
}

static PyObject *
Pointer_get_contents_lock_held(PyObject *self, void *closure)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(self);
    void *deref = *(void **)_CDataObject_CAST(self)->b_ptr;
    if (deref == NULL) {
        PyErr_SetString(PyExc_ValueError,
                        "NULL pointer access");
        return NULL;
    }

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, self, &stginfo) < 0) {
        return NULL;
    }
    assert(stginfo); /* Cannot be NULL for pointer instances */

    return PyCData_FromBaseObj(st, stginfo->proto, self, 0, deref);
}

static PyObject *
Pointer_get_contents(PyObject *self, void *closure)
{
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(self);
    res = Pointer_get_contents_lock_held(self, closure);
    Py_END_CRITICAL_SECTION();
    return res;
}

static int
Pointer_set_contents_lock_held(PyObject *op, PyObject *value, void *closure)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(op);
    CDataObject *dst;
    PyObject *keep;
    CDataObject *self = _CDataObject_CAST(op);

    ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(self)));
    StgInfo *stginfo;
    if (PyStgInfo_FromObject(st, op, &stginfo) < 0) {
        return -1;
    }
    assert(stginfo); /* Cannot be NULL for pointer instances */
    assert(stginfo->proto);
    char *target_ptr = self->b_ptr;
    CDataPreWritePin isinst_pin = {{NULL, 0}, NULL, NULL};
    int has_isinst_pin = 0;
    if (!CDataObject_Check(st, value)) {
        isinst_pin = cdata_prewrite_pin_capture(
            st, self, target_ptr, (Py_ssize_t)sizeof(void *));
        has_isinst_pin = 1;
        int res = PyObject_IsInstance(value, stginfo->proto);
        if (res == -1) {
            cdata_prewrite_pin_release(&isinst_pin);
            return -1;
        }
        if (!res) {
            cdata_prewrite_pin_release(&isinst_pin);
            PyErr_Format(PyExc_TypeError,
                         "expected %s instead of %s",
                         ((PyTypeObject *)(stginfo->proto))->tp_name,
                         Py_TYPE(value)->tp_name);
            return -1;
        }
        target_ptr = cdata_prewrite_pin_resolve(
            &isinst_pin, target_ptr, (Py_ssize_t)sizeof(void *));
        if (target_ptr == NULL) {
            cdata_prewrite_pin_release(&isinst_pin);
            PyErr_SetString(
                PyExc_ValueError,
                "ctypes destination buffer invalidated during assignment");
            return -1;
        }
    }

    dst = (CDataObject *)value;
    keep = GetKeepedObjects(dst);
    if (keep == NULL) {
        if (has_isinst_pin) {
            cdata_prewrite_pin_release(&isinst_pin);
        }
        return -1;
    }
    /* Hold a strong ref across KeepRefDeferred_Release() so a synchronous
       C tp_dealloc mutating dst->b_objects cannot dangle keep. */
    Py_INCREF(keep);

    CDataOwnedAnchor self_anchor = cdata_owned_anchor_capture(
        self, target_ptr, (Py_ssize_t)sizeof(void *));
    void *old_ptr = NULL;
    memcpy(&old_ptr, target_ptr, sizeof(void *));
    void *dst_ptr = dst->b_ptr;
    memcpy(target_ptr, &dst_ptr, sizeof(void *));

    /*
       A Pointer instance must keep the value it points to alive.  So, a
       pointer instance has b_length set to 2 instead of 1, and we set
       'value' itself as the second item of the b_objects list, additionally.
    */
    Py_INCREF(value);
    KeepRefDeferred deferred;
    if (-1 == KeepRef_defer(self, 1, value, &deferred,
                            &self_anchor, target_ptr,
                            (Py_ssize_t)sizeof(void *)))
    {
        cdata_rollback_write(st, &self_anchor, self, target_ptr,
                             &old_ptr, &dst_ptr,
                             (Py_ssize_t)sizeof(void *), &deferred);
        KeepRefDeferred_Release(&deferred);
        if (has_isinst_pin) {
            cdata_prewrite_pin_release(&isinst_pin);
        }
        Py_DECREF(keep);
        return -1;
    }

    int superseded = deferred.superseded;
    if (!superseded && self_anchor.root != NULL && dst->b_ptr != dst_ptr) {
        char *live_ptr = cdata_owned_anchor_resolve(
            &self_anchor, (Py_ssize_t)sizeof(void *));
        if (live_ptr != NULL &&
            memcmp(live_ptr, &dst_ptr, sizeof(void *)) == 0)
        {
            void *cur_dst_ptr = dst->b_ptr;
            memcpy(live_ptr, &cur_dst_ptr, sizeof(void *));
        }
    }
    KeepRefDeferred_Release(&deferred);
    if (has_isinst_pin) {
        cdata_prewrite_pin_release(&isinst_pin);
    }

    if (superseded) {
        Py_DECREF(keep);
        return 0;
    }
    return KeepRef(self, 0, keep);
}

static int
Pointer_set_contents(PyObject *op, PyObject *value, void *closure)
{
    if (value == NULL) {
        PyErr_SetString(PyExc_TypeError,
                        "Pointer does not support item deletion");
        return -1;
    }
    int res;
    Py_BEGIN_CRITICAL_SECTION2(op, value);
    res = Pointer_set_contents_lock_held(op, value, closure);
    Py_END_CRITICAL_SECTION2();
    return res;
}

static PyGetSetDef Pointer_getsets[] = {
    { "contents", Pointer_get_contents, Pointer_set_contents,
      "the object this pointer points to (read-write)", NULL },
    { NULL, NULL }
};

static int
Pointer_init(PyObject *self, PyObject *args, PyObject *kw)
{
    PyObject *value = NULL;
    if (!PyArg_UnpackTuple(args, "POINTER", 0, 1, &value))
        return -1;
    if (value == NULL)
        return 0;
    return Pointer_set_contents(self, value, NULL);
}

static PyObject *
Pointer_new(PyTypeObject *type, PyObject *args, PyObject *kw)
{
    ctypes_state *st = get_module_state_by_def(Py_TYPE(type));
    StgInfo *info;
    if (PyStgInfo_FromType(st, (PyObject *)type, &info) < 0) {
        return NULL;
    }
    if (!info || !info->proto) {
        PyErr_SetString(PyExc_TypeError,
                        "Cannot create instance: has no _type_");
        return NULL;
    }
    return generic_pycdata_new(st, type, args, kw);
}

static int
copy_pointer_to_list_lock_held(PyObject *myself, PyObject *np, Py_ssize_t len,
                               Py_ssize_t start, Py_ssize_t step)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(myself);
    Py_ssize_t i;
    size_t cur;
    for (cur = start, i = 0; i < len; cur += step, i++) {
        PyObject *v = Pointer_item_impl(myself, cur);
        if (!v) {
            return -1;
        }
        PyList_SET_VALUE(np, i, PyValue_PrepareOwned(v));
    }

    return 0;
}

/* PyNumber_AsSsize_t(field, PyExc_ValueError) of a slice field other than
   None: an inline int is read directly, and only an inline float, which has
   no __index__, boxes to raise the TypeError. */
static Py_ssize_t
slice_field_as_ssize_t(PyValueBorrow field)
{
    if (PyValue_IsInlineInt(field)) {
        return (Py_ssize_t)PyValue_InlineInt64(field);
    }
    PyObject *obj = _PyValue_AsObjectAt(field, BOX_SITE_FIELD);
    if (obj == NULL) {
        return -1;
    }
    Py_ssize_t result = _PyValue_AsSsize_t(PyValue_FromObjectBorrow(obj), PyExc_ValueError);
    Py_DECREF(obj);
    return result;
}

static PyObject *
Pointer_subscript(PyObject *myself, PyObject *item)
{
    CDataObject *self = _CDataObject_CAST(myself);
    if (PyIndex_Check(item)) {
        Py_ssize_t i = _PyValue_AsSsize_t(PyValue_FromObjectBorrow(item), PyExc_IndexError);
        if (i == -1 && PyErr_Occurred())
            return NULL;
        return Pointer_item(myself, i);
    }
    else if (PySlice_Check(item)) {
        PySliceObject *slice = (PySliceObject *)item;
        Py_ssize_t start, stop, step;
        PyObject *np;
        PyObject *proto;
        Py_ssize_t i, len;
        size_t cur;

        /* Since pointers have no length, and we want to apply
           different semantics to negative indices than normal
           slicing, we have to dissect the slice object ourselves.*/
        if (PyValue_IsNone(slice->step)) {
            step = 1;
        }
        else {
            step = slice_field_as_ssize_t(PyValue_Borrow(slice->step));
            if (step == -1 && PyErr_Occurred())
                return NULL;
            if (step == 0) {
                PyErr_SetString(PyExc_ValueError,
                                "slice step cannot be zero");
                return NULL;
            }
        }
        if (PyValue_IsNone(slice->start)) {
            if (step < 0) {
                PyErr_SetString(PyExc_ValueError,
                                "slice start is required "
                                "for step < 0");
                return NULL;
            }
            start = 0;
        }
        else {
            start = slice_field_as_ssize_t(PyValue_Borrow(slice->start));
            if (start == -1 && PyErr_Occurred())
                return NULL;
        }
        if (PyValue_IsNone(slice->stop)) {
            PyErr_SetString(PyExc_ValueError,
                            "slice stop is required");
            return NULL;
        }
        stop = slice_field_as_ssize_t(PyValue_Borrow(slice->stop));
        if (stop == -1 && PyErr_Occurred())
            return NULL;
        if ((step > 0 && start > stop) ||
            (step < 0 && start < stop))
            len = 0;
        else if (step > 0)
            len = (stop - start - 1) / step + 1;
        else
            len = (stop - start + 1) / step + 1;

        ctypes_state *st = get_module_state_by_def(Py_TYPE(Py_TYPE(myself)));
        StgInfo *stginfo;
        if (PyStgInfo_FromObject(st, myself, &stginfo) < 0) {
            return NULL;
        }
        assert(stginfo); /* Cannot be NULL for pointer instances */
        proto = stginfo->proto;
        assert(proto);
        StgInfo *iteminfo;
        if (PyStgInfo_FromType(st, proto, &iteminfo) < 0) {
            return NULL;
        }
        assert(iteminfo);
        if (iteminfo->getfunc == _ctypes_get_fielddesc("c")->getfunc) {
            char *dest;

            if (len <= 0)
                return Py_GetConstant(Py_CONSTANT_EMPTY_BYTES);
            if (step == 1) {
                PyObject *res;
                Py_BEGIN_CRITICAL_SECTION(self);
                char *ptr = *(void **)self->b_ptr;
                res = PyBytes_FromStringAndSize(ptr + start,
                                                len);
                Py_END_CRITICAL_SECTION();
                return res;
            }
            dest = (char *)PyMem_Malloc(len);
            if (dest == NULL)
                return PyErr_NoMemory();
            Py_BEGIN_CRITICAL_SECTION(self);
            char *ptr = *(void **)self->b_ptr;
            for (cur = start, i = 0; i < len; cur += step, i++) {
                dest[i] = ptr[cur];
            }
            Py_END_CRITICAL_SECTION();
            np = PyBytes_FromStringAndSize(dest, len);
            PyMem_Free(dest);
            return np;
        }
        if (iteminfo->getfunc == _ctypes_get_fielddesc("u")->getfunc) {
            wchar_t *dest;

            if (len <= 0)
                return Py_GetConstant(Py_CONSTANT_EMPTY_STR);
            if (step == 1) {
                PyObject *res;
                Py_BEGIN_CRITICAL_SECTION(self);
                wchar_t *ptr = *(wchar_t **)self->b_ptr;
                res = PyUnicode_FromWideChar(ptr + start,
                                             len);
                Py_END_CRITICAL_SECTION();
                return res;
            }
            dest = PyMem_New(wchar_t, len);
            if (dest == NULL)
                return PyErr_NoMemory();
            Py_BEGIN_CRITICAL_SECTION(self);
            wchar_t *ptr = *(wchar_t **)self->b_ptr;
            for (cur = start, i = 0; i < len; cur += step, i++) {
                dest[i] = ptr[cur];
            }
            Py_END_CRITICAL_SECTION();
            np = PyUnicode_FromWideChar(dest, len);
            PyMem_Free(dest);
            return np;
        }

        np = PyList_New(len);
        if (np == NULL)
            return NULL;

        int res;
        Py_BEGIN_CRITICAL_SECTION(myself);
        res = copy_pointer_to_list_lock_held(myself, np, len, start, step);
        Py_END_CRITICAL_SECTION();
        if (res < 0) {
            Py_DECREF(np);
            return NULL;
        }

        return np;
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "Pointer indices must be integer");
        return NULL;
    }
}

/*[clinic input]
@critical_section
_ctypes._Pointer.__bool__ as Pointer_bool
[clinic start generated code]*/

static int
Pointer_bool_impl(PyObject *self)
/*[clinic end generated code: output=0139acaf4d395a69 input=672b8d35e7e0752d]*/
{
    return *(void **)_CDataObject_CAST(self)->b_ptr != NULL;
}

static PyType_Slot pycpointer_slots[] = {
    {Py_tp_doc, (void *)PyDoc_STR(
                    "Private, abstract base class for pointers.\n"
                    "\n"
                    "Concrete pointer types are created by calling POINTER() "
                    "with the type that will be pointed to; this is done "
                    "automatically by pointer().\n"
                    "\n"
                    "If a pointer points to an array, its elements can be read "
                    "and written using standard subscript and slice accesses. "
                    "Pointer objects have no size, so len() will raise "
                    "TypeError. Negative subscripts will read from the memory "
                    "before the pointer (as in C), and out-of-range subscripts "
                    "will probably crash with an access violation (if you’re lucky).")},
    {Py_tp_getset, Pointer_getsets},
    {Py_tp_init, Pointer_init},
    {Py_tp_new, Pointer_new},
    {Py_bf_getbuffer, PyCData_NewGetBuffer},
    {Py_nb_bool, Pointer_bool},
    {Py_mp_subscript, Pointer_subscript},
    {Py_sq_item, Pointer_item},
    {Py_sq_ass_item, Pointer_ass_item},
    {0, NULL},
};

static PyType_Spec pycpointer_spec = {
    .name = "_ctypes._Pointer",
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE),
    .slots = pycpointer_slots,
};

/******************************************************************/
/*
 *  Module initialization.
 */

PyDoc_STRVAR(_ctypes__doc__,
"Create and manipulate C compatible data types in Python.");

#ifdef MS_WIN32

PyDoc_STRVAR(comerror_doc, "Raised when a COM method call failed.");

int
comerror_init(PyObject *self, PyObject *args, PyObject *kwds)
{
    PyObject *hresult, *text, *details;
    PyObject *a;
    int status;

    if (!_PyArg_NoKeywords(Py_TYPE(self)->tp_name, kwds))
        return -1;

    if (!PyArg_ParseTuple(args, "OOO:COMError", &hresult, &text, &details))
        return -1;

    a = PySequence_GetSlice(args, 1, PyTuple_GET_SIZE(args));
    if (!a)
        return -1;
    status = PyObject_SetAttrString(self, "args", a);
    Py_DECREF(a);
    if (status < 0)
        return -1;

    if (PyObject_SetAttrString(self, "hresult", hresult) < 0)
        return -1;

    if (PyObject_SetAttrString(self, "text", text) < 0)
        return -1;

    if (PyObject_SetAttrString(self, "details", details) < 0)
        return -1;

    Py_INCREF(args);
    Py_SETREF(((PyBaseExceptionObject *)self)->args, args);

    return 0;
}

static int
comerror_clear(PyObject *self)
{
    return ((PyTypeObject *)PyExc_BaseException)->tp_clear(self);
}

static int
comerror_traverse(PyObject *self, visitproc visit, void *arg)
{
    Py_VISIT(Py_TYPE(self));
    return ((PyTypeObject *)PyExc_BaseException)->tp_traverse(self, visit, arg);
}

static void
comerror_dealloc(PyObject *self)
{
    PyTypeObject *tp = Py_TYPE(self);
    PyObject_GC_UnTrack(self);
    (void)comerror_clear(self);
    tp->tp_free(self);
    Py_DECREF(tp);
}

static PyType_Slot comerror_slots[] = {
    {Py_tp_doc, (void *)PyDoc_STR(comerror_doc)},
    {Py_tp_init, comerror_init},
    {Py_tp_traverse, comerror_traverse},
    {Py_tp_dealloc, comerror_dealloc},
    {Py_tp_clear, comerror_clear},
    {0, NULL},
};

static PyType_Spec comerror_spec = {
    .name = "_ctypes.COMError",
    .basicsize = sizeof(PyBaseExceptionObject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_IMMUTABLETYPE),
    .slots = comerror_slots,
};

#endif  // MS_WIN32

static PyObject *
string_at(const char *ptr, int size)
{
    if (PySys_Audit("ctypes.string_at", "ni", (Py_ssize_t)ptr, size) < 0) {
        return NULL;
    }
    if (size == -1)
        return PyBytes_FromStringAndSize(ptr, strlen(ptr));
    return PyBytes_FromStringAndSize(ptr, size);
}

static int
cast_check_pointertype(ctypes_state *st, PyObject *arg)
{
    if (PyCPointerTypeObject_Check(st, arg)) {
        return 1;
    }
    if (PyCFuncPtrTypeObject_Check(st, arg)) {
        return 1;
    }
    StgInfo *info;
    if (PyStgInfo_FromType(st, arg, &info) < 0) {
        return 0;
    }
    if (info != NULL && info->proto != NULL) {
        if (PyUnicode_Check(info->proto)
            && (strchr("sPzUZXO", PyUnicode_AsUTF8(info->proto)[0]))) {
            /* simple pointer types, c_void_p, c_wchar_p, BSTR, ... */
            return 1;
        }
    }
    PyErr_Format(PyExc_TypeError,
                 "cast() argument 2 must be a pointer type, not %s",
                 PyType_Check(arg)
                 ? ((PyTypeObject *)arg)->tp_name
                 : Py_TYPE(arg)->tp_name);
    return 0;
}

static PyObject *
cast_lock_held(void *ptr, PyObject *src, PyObject *ctype)
{
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(src);
    PyObject *mod = PyType_GetModuleByDef(Py_TYPE(ctype), &_ctypesmodule);
    if (!mod) {
        PyErr_SetString(PyExc_TypeError,
                        "cast() argument 2 must be a pointer type");
        return NULL;
    }
    ctypes_state *st = get_module_state(mod);

    CDataObject *result;
    if (cast_check_pointertype(st, ctype) == 0) {
        return NULL;
    }
    result = (CDataObject *)_PyObject_CallNoArgs(ctype);
    if (result == NULL)
        return NULL;

    /*
      The casted objects '_objects' member:

      It must certainly contain the source objects one.
      It must contain the source object itself.
     */
    if (CDataObject_Check(st, src)) {
        CDataObject *obj = (CDataObject *)src;
        CDataObject *container;

        /* PyCData_GetContainer will initialize src.b_objects, we need
           this so it can be shared */
        container = PyCData_GetContainer(obj);
        if (container == NULL)
            goto failed;

        /* But we need a dictionary! */
        if (obj->b_objects == Py_None) {
            Py_DECREF(Py_None);
            obj->b_objects = PyDict_New();
            if (obj->b_objects == NULL)
                goto failed;
        }
        result->b_objects = Py_XNewRef(obj->b_objects);
        if (result->b_objects && PyDict_CheckExact(result->b_objects)) {
            PyObject *index;
            int rc;
            index = PyLong_FromVoidPtr((void *)src);
            if (index == NULL)
                goto failed;
            rc = PyDict_SetValue(result->b_objects, PyValue_FromObjectBorrow(index), PyValue_FromObjectBorrow(src));
            Py_DECREF(index);
            if (rc == -1)
                goto failed;
        }
    }
    /* Should we assert that result is a pointer type? */
    memcpy(result->b_ptr, &ptr, sizeof(void *));
    return (PyObject *)result;

  failed:
    Py_DECREF(result);
    return NULL;
}

static PyObject *
cast(void *ptr, PyObject *src, PyObject *ctype)
{
    PyObject *res;
    Py_BEGIN_CRITICAL_SECTION(src);
    res = cast_lock_held(ptr, src, ctype);
    Py_END_CRITICAL_SECTION();
    return res;
}

static PyObject *
wstring_at(const wchar_t *ptr, int size)
{
    Py_ssize_t ssize = size;
    if (PySys_Audit("ctypes.wstring_at", "nn", (Py_ssize_t)ptr, ssize) < 0) {
        return NULL;
    }
    if (ssize == -1)
        ssize = wcslen(ptr);
    return PyUnicode_FromWideChar(ptr, ssize);
}

static PyObject *
memoryview_at(void *ptr, Py_ssize_t size, int readonly)
{
    if (PySys_Audit("ctypes.memoryview_at", "nni",
                    (Py_ssize_t)ptr, size, readonly) < 0) {
        return NULL;
    }
    if (size < 0) {
        PyErr_Format(PyExc_ValueError,
                     "memoryview_at: size is negative (or overflowed): %zd",
                     size);
        return NULL;
    }
    return PyMemoryView_FromMemory(ptr, size,
                                   readonly ? PyBUF_READ : PyBUF_WRITE);
}

static int
_ctypes_add_types(PyObject *mod)
{
#define TYPE_READY(TYPE) \
    if (PyType_Ready(TYPE) < 0) { \
        return -1; \
    }
#define CREATE_TYPE(TP, SPEC, META, BASE) do {                      \
    PyObject *type = PyType_FromMetaclass(META, mod, SPEC,          \
                                          (PyObject *)BASE);        \
    if (type == NULL) {                                             \
        return -1;                                                  \
    }                                                               \
    TP = (PyTypeObject *)type;                                      \
} while (0)

#define MOD_ADD_TYPE(TP, SPEC, META, BASE) do {                     \
    CREATE_TYPE(TP, SPEC, META, BASE);                              \
    if (PyModule_AddType(mod, (PyTypeObject *)(TP)) < 0) {          \
        return -1;                                                  \
    }                                                               \
} while (0)

    ctypes_state *st = get_module_state(mod);

    /* Note:
       ob_type is the metatype (the 'type'), defaults to PyType_Type,
       tp_base is the base type, defaults to 'object' aka PyBaseObject_Type.
    */
    CREATE_TYPE(st->PyCArg_Type, &carg_spec, NULL, NULL);
    CREATE_TYPE(st->PyCThunk_Type, &cthunk_spec, NULL, NULL);
    st->PyCData_Type = (PyTypeObject *)PyCData_create_type(mod);
    if (st->PyCData_Type == NULL) {
        return -1;
    }

    // Common Metaclass
    CREATE_TYPE(st->PyCType_Type, &pyctype_type_spec,
                NULL, &PyType_Type);

    /*************************************************
     *
     * Metaclasses
     */
    CREATE_TYPE(st->PyCStructType_Type, &pycstruct_type_spec,
                NULL, st->PyCType_Type);
    CREATE_TYPE(st->UnionType_Type, &union_type_spec,
                NULL, st->PyCType_Type);
    CREATE_TYPE(st->PyCPointerType_Type, &pycpointer_type_spec,
                NULL, st->PyCType_Type);
    CREATE_TYPE(st->PyCArrayType_Type, &pycarray_type_spec,
                NULL, st->PyCType_Type);
    CREATE_TYPE(st->PyCSimpleType_Type, &pycsimple_type_spec,
                NULL, st->PyCType_Type);
    CREATE_TYPE(st->PyCFuncPtrType_Type, &pycfuncptr_type_spec,
                NULL, st->PyCType_Type);

    /*************************************************
     *
     * Classes using a custom metaclass
     */

    MOD_ADD_TYPE(st->Struct_Type, &pycstruct_spec,
                 st->PyCStructType_Type, st->PyCData_Type);
    MOD_ADD_TYPE(st->Union_Type, &pycunion_spec,
                 st->UnionType_Type, st->PyCData_Type);
    MOD_ADD_TYPE(st->PyCPointer_Type, &pycpointer_spec,
                 st->PyCPointerType_Type, st->PyCData_Type);
    MOD_ADD_TYPE(st->PyCArray_Type, &pycarray_spec,
                 st->PyCArrayType_Type, st->PyCData_Type);
    MOD_ADD_TYPE(st->Simple_Type, &pycsimple_spec,
                 st->PyCSimpleType_Type, st->PyCData_Type);
    MOD_ADD_TYPE(st->PyCFuncPtr_Type, &pycfuncptr_spec,
                 st->PyCFuncPtrType_Type, st->PyCData_Type);

    /*************************************************
     *
     * Simple classes
     */

    MOD_ADD_TYPE(st->PyCField_Type, &cfield_spec, NULL, NULL);

    /*************************************************
     *
     * Other stuff
     */

    CREATE_TYPE(st->DictRemover_Type, &dictremover_spec, NULL, NULL);
    CREATE_TYPE(st->StructParam_Type, &structparam_spec, NULL, NULL);
    _PyGC_RegisterTraceTraverse(PyDict_Type.tp_traverse,
                                ctypes_dict_trace_traverse);

#ifdef MS_WIN32
    CREATE_TYPE(st->PyComError_Type, &comerror_spec, NULL, PyExc_Exception);
#endif

#undef TYPE_READY
#undef MOD_ADD_TYPE
#undef CREATE_TYPE
    return 0;
}


static int
_ctypes_add_objects(PyObject *mod)
{
#define MOD_ADD(name, expr) \
    do { \
        if (PyModule_Add(mod, name, (expr)) < 0) { \
            return -1; \
        } \
    } while (0)

    ctypes_state *st = get_module_state(mod);

#ifdef MS_WIN32
    MOD_ADD("COMError", Py_NewRef(st->PyComError_Type));
    MOD_ADD("FUNCFLAG_HRESULT", PyLong_FromLong(FUNCFLAG_HRESULT));
    MOD_ADD("FUNCFLAG_STDCALL", PyLong_FromLong(FUNCFLAG_STDCALL));
#endif
    MOD_ADD("FUNCFLAG_CDECL", PyLong_FromLong(FUNCFLAG_CDECL));
    MOD_ADD("FUNCFLAG_USE_ERRNO", PyLong_FromLong(FUNCFLAG_USE_ERRNO));
    MOD_ADD("FUNCFLAG_USE_LASTERROR", PyLong_FromLong(FUNCFLAG_USE_LASTERROR));
    MOD_ADD("FUNCFLAG_PYTHONAPI", PyLong_FromLong(FUNCFLAG_PYTHONAPI));

    MOD_ADD("_memmove_addr", PyLong_FromVoidPtr(memmove));
    MOD_ADD("_memset_addr", PyLong_FromVoidPtr(memset));
    MOD_ADD("_string_at_addr", PyLong_FromVoidPtr(string_at));
    MOD_ADD("_cast_addr", PyLong_FromVoidPtr(cast));
    MOD_ADD("_wstring_at_addr", PyLong_FromVoidPtr(wstring_at));
    MOD_ADD("_memoryview_at_addr", PyLong_FromVoidPtr(memoryview_at));

/* If RTLD_LOCAL is not defined (Windows!), set it to zero. */
#if !HAVE_DECL_RTLD_LOCAL
#  define RTLD_LOCAL 0
#endif

/* If RTLD_GLOBAL is not defined (cygwin), set it to the same value as
   RTLD_LOCAL. */
#if !HAVE_DECL_RTLD_GLOBAL
#  define RTLD_GLOBAL RTLD_LOCAL
#endif
    MOD_ADD("RTLD_LOCAL", PyLong_FromLong(RTLD_LOCAL));
    MOD_ADD("RTLD_GLOBAL", PyLong_FromLong(RTLD_GLOBAL));
    MOD_ADD("CTYPES_MAX_ARGCOUNT", PyLong_FromLong(CTYPES_MAX_ARGCOUNT));
    MOD_ADD("ArgumentError", Py_NewRef(st->PyExc_ArgError));
    MOD_ADD("SIZEOF_TIME_T", PyLong_FromSsize_t(SIZEOF_TIME_T));
    return 0;
#undef MOD_ADD
}


#ifdef FFI_VERSION_NUMBER
PyDoc_STRVAR(libffi_version_info__doc__,
"ctypes.libffi_version_info\n\
\n\
libffi version information as a named tuple.");

static PyStructSequence_Field libffi_version_info_fields[] = {
    {"major", "Major release number"},
    {"minor", "Minor release number"},
    {"patch", "Patch release number"},
    {0}
};

static PyStructSequence_Desc libffi_version_info_desc = {
    "ctypes.libffi_version_info",   /* name */
    libffi_version_info__doc__,     /* doc */
    libffi_version_info_fields,     /* fields */
    3
};

static PyObject *
make_libffi_version_info(PyTypeObject *type, unsigned long number)
{
    PyObject *version;
    int pos = 0;
    unsigned long major = number / 10000;
    unsigned long minor = (number % 10000) / 100;
    unsigned long patch = number % 100;

    version = PyStructSequence_New(type);
    if (version == NULL) {
        return NULL;
    }

#define SetItem(VALUE) \
    PyStructSequence_SET_VALUE(version, pos++, PyValue_PrepareOwned(_PyObject_CAST(VALUE))); \
    if (PyErr_Occurred()) { \
        Py_DECREF(version); \
        return NULL; \
    }

    SetItem(PyLong_FromUnsignedLong(major))
    SetItem(PyLong_FromUnsignedLong(minor))
    SetItem(PyLong_FromUnsignedLong(patch))
#undef SetItem

    return version;
}

static int
_ctypes_add_version_constants(PyObject *mod)
{
    if (PyModule_AddStringConstant(mod, "LIBFFI_VERSION",
                                   FFI_VERSION_STRING) < 0) {
        return -1;
    }
    if (PyModule_AddStringConstant(mod, "libffi_version",
                                   ffi_get_version()) < 0) {
        return -1;
    }
    PyTypeObject *version_type;
    version_type = PyStructSequence_NewType(&libffi_version_info_desc);
    if (version_type == NULL) {
        return -1;
    }
    if (PyModule_Add(mod, "LIBFFI_VERSION_INFO",
            make_libffi_version_info(version_type, FFI_VERSION_NUMBER)) < 0)
    {
        Py_DECREF(version_type);
        return -1;
    }
    if (PyModule_Add(mod, "libffi_version_info",
            make_libffi_version_info(version_type,
                                     ffi_get_version_number())) < 0)
    {
        Py_DECREF(version_type);
        return -1;
    }
    Py_DECREF(version_type);
    return 0;
}
#endif

static int
_ctypes_mod_exec(PyObject *mod)
{
    // See https://github.com/python/cpython/issues/128485
    // This allocates some memory and then frees it to ensure that the
    // the dlmalloc allocator initializes itself to avoid data races
    // in free-threading.
    void *codeloc = NULL;
    void *ptr = Py_ffi_closure_alloc(sizeof(void *), &codeloc);
    if (ptr == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    Py_ffi_closure_free(ptr);

    _ctypes_init_fielddesc();

    ctypes_state *st = get_module_state(mod);
    memset(&st->keepref_stack, 0, sizeof(st->keepref_stack));
    st->inline_box_cache = ctypes_inline_box_cache_acquire();
    if (st->inline_box_cache == NULL) {
        return -1;
    }
    st->_unpickle = PyObject_GetAttrString(mod, "_unpickle");
    if (st->_unpickle == NULL) {
        return -1;
    }

    st->PyExc_ArgError = PyErr_NewException("ctypes.ArgumentError", NULL, NULL);
    if (!st->PyExc_ArgError) {
        return -1;
    }

    st->array_cache = PyDict_New();
    if (st->array_cache == NULL) {
        return -1;
    }

#ifdef WORDS_BIGENDIAN
    st->swapped_suffix = PyUnicode_InternFromString("_le");
#else
    st->swapped_suffix = PyUnicode_InternFromString("_be");
#endif
    if (st->swapped_suffix == NULL) {
        return -1;
    }

    st->error_object_name = PyUnicode_InternFromString("ctypes.error_object");
    if (st->error_object_name == NULL) {
        return -1;
    }

    if (_ctypes_add_types(mod) < 0) {
        return -1;
    }

    if (_ctypes_add_objects(mod) < 0) {
        return -1;
    }
#ifdef FFI_VERSION_NUMBER
    if (_ctypes_add_version_constants(mod) < 0) {
        return -1;
    }
#endif
    return 0;
}


static int
module_traverse(PyObject *module, visitproc visit, void *arg) {
    ctypes_state *st = get_module_state(module);
    Py_VISIT(st->_unpickle);
    Py_VISIT(st->array_cache);
    Py_VISIT(st->error_object_name);
    Py_VISIT(st->PyExc_ArgError);
    Py_VISIT(st->swapped_suffix);

    Py_VISIT(st->DictRemover_Type);
    Py_VISIT(st->PyCArg_Type);
    Py_VISIT(st->PyCField_Type);
    Py_VISIT(st->PyCThunk_Type);
    Py_VISIT(st->StructParam_Type);
    Py_VISIT(st->PyCStructType_Type);
    Py_VISIT(st->UnionType_Type);
    Py_VISIT(st->PyCPointerType_Type);
    Py_VISIT(st->PyCArrayType_Type);
    Py_VISIT(st->PyCSimpleType_Type);
    Py_VISIT(st->PyCFuncPtrType_Type);
    Py_VISIT(st->PyCData_Type);
    Py_VISIT(st->Struct_Type);
    Py_VISIT(st->Union_Type);
    Py_VISIT(st->PyCArray_Type);
    Py_VISIT(st->Simple_Type);
    Py_VISIT(st->PyCPointer_Type);
    Py_VISIT(st->PyCFuncPtr_Type);
#ifdef MS_WIN32
    Py_VISIT(st->PyComError_Type);
#endif
    Py_VISIT(st->PyCType_Type);
    return 0;
}

static int
module_clear(PyObject *module) {
    ctypes_state *st = get_module_state(module);
    Py_CLEAR(st->_unpickle);
    Py_CLEAR(st->array_cache);
    Py_CLEAR(st->error_object_name);
    Py_CLEAR(st->PyExc_ArgError);
    Py_CLEAR(st->swapped_suffix);

    Py_CLEAR(st->DictRemover_Type);
    Py_CLEAR(st->PyCArg_Type);
    Py_CLEAR(st->PyCField_Type);
    Py_CLEAR(st->PyCThunk_Type);
    Py_CLEAR(st->StructParam_Type);
    Py_CLEAR(st->PyCStructType_Type);
    Py_CLEAR(st->UnionType_Type);
    Py_CLEAR(st->PyCPointerType_Type);
    Py_CLEAR(st->PyCArrayType_Type);
    Py_CLEAR(st->PyCSimpleType_Type);
    Py_CLEAR(st->PyCFuncPtrType_Type);
    Py_CLEAR(st->PyCData_Type);
    Py_CLEAR(st->Struct_Type);
    Py_CLEAR(st->Union_Type);
    Py_CLEAR(st->PyCArray_Type);
    Py_CLEAR(st->Simple_Type);
    Py_CLEAR(st->PyCPointer_Type);
    Py_CLEAR(st->PyCFuncPtr_Type);
#ifdef MS_WIN32
    Py_CLEAR(st->PyComError_Type);
#endif
    Py_CLEAR(st->PyCType_Type);
    return 0;
}

static void
module_free(void *module)
{
    ctypes_state *st = get_module_state((PyObject *)module);
    CDataInlineBoxCache *cache = st->inline_box_cache;
    st->inline_box_cache = NULL;
    ctypes_inline_box_cache_release(cache);
    (void)module_clear((PyObject *)module);
}

static PyModuleDef_Slot module_slots[] = {
    _Py_ABI_SLOT,
    {Py_mod_exec, _ctypes_mod_exec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};

struct PyModuleDef _ctypesmodule = {
    PyModuleDef_HEAD_INIT,
    .m_name = "_ctypes",
    .m_doc = _ctypes__doc__,
    .m_size = sizeof(ctypes_state),
    .m_methods = _ctypes_module_methods,
    .m_slots = module_slots,
    .m_traverse = module_traverse,
    .m_clear = module_clear,
    .m_free = module_free,
};

PyMODINIT_FUNC
PyInit__ctypes(void)
{
    return PyModuleDef_Init(&_ctypesmodule);
}
