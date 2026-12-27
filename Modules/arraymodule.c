/* Array object implementation */

/* An array is a uniform list -- all items have the same type.
   The item type is restricted to simple C types like int or float */

#ifndef Py_BUILD_CORE_BUILTIN
#  define Py_BUILD_CORE_MODULE 1
#endif

#define Py_VALUE_CORE 1
#include "Python.h"
#include "pycore_abstract.h"      // _PyNumber_Index()
#include "pycore_bytesobject.h"   // _PyBytes_RepeatBuffer
#include "pycore_call.h"          // _PyObject_CallMethod()
#include "pycore_ceval.h"         // _PyEval_GetBuiltin()
#include "pycore_finalizer_queue.h" // _PyValue_XCloseDraining()
#include "pycore_floatobject.h"   // _PY_FLOAT_BIG_ENDIAN
#include "pycore_list.h"          // PyList_AppendValue()
#include "pycore_long_value.h"   // _PyValue_AsLong()
#include "pycore_modsupport.h"    // _PyArg_NoKeywords()
#include "pycore_moduleobject.h"  // _PyModule_GetState()
#include "pycore_object.h"        // _PyObject_GC_TRACK()
#include "pycore_slots.h"         // _Py_value_item
#include "pycore_tuple.h"         // _PyTuple_FromPairSteal
#include "pycore_value.h"        // PyValue_FromObjectBorrow()
#include "pycore_value_ops.h"    // _PyValue_RichCompareBool()
#include "pycore_value_slots.h"// _PyValue_FromObjectResult()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()

#include <stddef.h>               // offsetof()
#include <stdbool.h>

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
module array
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=7d1b8d7f5958fd83]*/

struct arrayobject; /* Forward */
static struct PyModuleDef arraymodule;

/* All possible arraydescr values are defined in the vector "descriptors"
 * below.  That's defined later because the appropriate get and set
 * functions aren't visible yet.
 */
struct arraydescr {
    char typecode[3];  // big enough to store "Zd\0"
    int itemsize;
    PyValue (*getitem)(struct arrayobject *, Py_ssize_t);
    int (*setitem)(struct arrayobject *, Py_ssize_t, PyValueBorrow);
    int (*compareitems)(const void *, const void *, Py_ssize_t);
    int is_integer_type;
    int is_signed;
};

typedef struct arrayobject {
    PyObject_VAR_HEAD
    char *ob_item;
    Py_ssize_t allocated;
    const struct arraydescr *ob_descr;
    PyObject *weakreflist; /* List of weak references */
    Py_ssize_t ob_exports;  /* Number of exported buffers */
} arrayobject;

typedef struct {
    PyObject_HEAD
    Py_ssize_t index;
    arrayobject *ao;
    PyValue (*getitem)(struct arrayobject *, Py_ssize_t);
} arrayiterobject;

typedef struct {
    PyTypeObject *ArrayType;
    PyTypeObject *ArrayIterType;

    PyObject *array_reconstructor;

    PyObject *str_read;
    PyObject *str_write;
    PyObject *str___dict__;
    PyObject *str_iter;
    PyObject *typecodes;
} array_state;

static array_state *
get_array_state(PyObject *module)
{
    return (array_state *)_PyModule_GetState(module);
}

#define find_array_state_by_type(tp) \
    (get_array_state(PyType_GetModuleByDef(tp, &arraymodule)))
#define get_array_state_by_class(cls) \
    (get_array_state(PyType_GetModule(cls)))

#define arrayobject_CAST(op)        ((arrayobject *)(op))
#define arrayiterobject_CAST(op)    ((arrayiterobject *)(op))

enum machine_format_code {
    UNKNOWN_FORMAT = -1,
    /* UNKNOWN_FORMAT is used to indicate that the machine format for an
     * array type code cannot be interpreted. When this occurs, a list of
     * Python objects is used to represent the content of the array
     * instead of using the memory content of the array directly. In that
     * case, the array_reconstructor mechanism is bypassed completely, and
     * the standard array constructor is used instead.
     */

    UNSIGNED_INT8 = 0,
    SIGNED_INT8 = 1,
    UNSIGNED_INT16_LE = 2,
    UNSIGNED_INT16_BE = 3,
    SIGNED_INT16_LE = 4,
    SIGNED_INT16_BE = 5,
    UNSIGNED_INT32_LE = 6,
    UNSIGNED_INT32_BE = 7,
    SIGNED_INT32_LE = 8,
    SIGNED_INT32_BE = 9,
    UNSIGNED_INT64_LE = 10,
    UNSIGNED_INT64_BE = 11,
    SIGNED_INT64_LE = 12,
    SIGNED_INT64_BE = 13,
    IEEE_754_FLOAT_LE = 14,
    IEEE_754_FLOAT_BE = 15,
    IEEE_754_DOUBLE_LE = 16,
    IEEE_754_DOUBLE_BE = 17,
    UTF16_LE = 18,
    UTF16_BE = 19,
    UTF32_LE = 20,
    UTF32_BE = 21,
    IEEE_754_FLOAT_COMPLEX_LE = 22,
    IEEE_754_FLOAT_COMPLEX_BE = 23,
    IEEE_754_DOUBLE_COMPLEX_LE = 24,
    IEEE_754_DOUBLE_COMPLEX_BE = 25,
    IEEE_754_FLOAT16_LE = 26,
    IEEE_754_FLOAT16_BE = 27
};
#define MACHINE_FORMAT_CODE_MIN 0
#define MACHINE_FORMAT_CODE_MAX 27


/*
 * Must come after arrayobject, arrayiterobject,
 * and enum machine_code_type definitions.
 */
#include "clinic/arraymodule.c.h"

#define array_Check(op, state) PyObject_TypeCheck(op, state->ArrayType)

static int
array_resize(arrayobject *self, Py_ssize_t newsize)
{
    char *items;
    size_t _new_size;

    if (self->ob_exports > 0 && newsize != Py_SIZE(self)) {
        PyErr_SetString(PyExc_BufferError,
            "cannot resize an array that is exporting buffers");
        return -1;
    }

    /* Bypass realloc() when a previous overallocation is large enough
       to accommodate the newsize.  If the newsize is 16 smaller than the
       current size, then proceed with the realloc() to shrink the array.
    */

    if (self->allocated >= newsize &&
        Py_SIZE(self) < newsize + 16 &&
        self->ob_item != NULL) {
        Py_SET_SIZE(self, newsize);
        return 0;
    }

    if (newsize == 0) {
        PyMem_Free(self->ob_item);
        self->ob_item = NULL;
        Py_SET_SIZE(self, 0);
        self->allocated = 0;
        return 0;
    }

    /* This over-allocates proportional to the array size, making room
     * for additional growth.  The over-allocation is mild, but is
     * enough to give linear-time amortized behavior over a long
     * sequence of appends() in the presence of a poorly-performing
     * system realloc().
     * The growth pattern is:  0, 4, 8, 16, 25, 34, 46, 56, 67, 79, ...
     * Note, the pattern starts out the same as for lists but then
     * grows at a smaller rate so that larger arrays only overallocate
     * by about 1/16th -- this is done because arrays are presumed to be more
     * memory critical.
     */

    _new_size = (newsize >> 4) + (Py_SIZE(self) < 8 ? 3 : 7) + newsize;
    items = self->ob_item;
    /* XXX The following multiplication and division does not optimize away
       like it does for lists since the size is not known at compile time */
    if (_new_size <= ((~(size_t)0) / self->ob_descr->itemsize))
        PyMem_RESIZE(items, char, (_new_size * self->ob_descr->itemsize));
    else
        items = NULL;
    if (items == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    self->ob_item = items;
    Py_SET_SIZE(self, newsize);
    self->allocated = _new_size;
    return 0;
}

/****************************************************************************
Get and Set functions for each type.
A Get function takes an arrayobject* and an integer index, returning the
array value at that index wrapped in an appropriate PyObject*.
A Set function takes an arrayobject, integer index, and PyObject*; sets
the array value at that index to the raw C data extracted from the PyObject*,
and returns 0 if successful, else nonzero on failure (PyObject* not of an
appropriate type or value).
Note that the basic Get and Set functions do NOT check that the index is
in bounds; that's the responsibility of the caller.
****************************************************************************/

/* Macro to check array buffer validity and bounds after calling
   user-defined methods (like __index__ or __float__) that might modify
   the array during the call.
*/
#define CHECK_ARRAY_BOUNDS(OP, IDX)                         \
    do {                                                    \
        if ((IDX) >= 0 && ((OP)->ob_item == NULL ||         \
                  (IDX) >= Py_SIZE((OP)))) {                \
            PyErr_SetString(PyExc_IndexError,               \
                    "array assignment index out of range"); \
            return -1;                                      \
        }                                                   \
    } while (0)

/* The setitem functions parse their value as PyArg_Parse() did, with its
   conversions and messages, but read the word itself: an inline int or float
   is never boxed. */

static int
array_parse_long(PyValueBorrow v, long min, long max, const char *what,
                 long *x)
{
    long ival = _PyValue_AsLong(v);
    if (ival == -1 && PyErr_Occurred()) {
        return -1;
    }
    if (ival < min) {
        PyErr_Format(PyExc_OverflowError, "%s is less than minimum", what);
        return -1;
    }
    if (ival > max) {
        PyErr_Format(PyExc_OverflowError, "%s is greater than maximum", what);
        return -1;
    }
    *x = ival;
    return 0;
}

static int
array_parse_double(PyValueBorrow v, double *x)
{
    if (PyValue_IsInlineFloat(v)) {
        *x = PyValue_InlineFloat(v);
        return 0;
    }
    double d = _PyValue_AsDouble(v);
    if (d == -1.0 && PyErr_Occurred()) {
        return -1;
    }
    *x = d;
    return 0;
}

static int
array_parse_complex(PyValueBorrow v, Py_complex *x)
{
    if (PyValue_IsObject(v)) {
        *x = PyComplex_AsCComplex(PyValue_AsKnownObjectBorrow(v));
        return PyErr_Occurred() ? -1 : 0;
    }
    /* An inline int or float has no __complex__. */
    if (array_parse_double(v, &x->real) < 0) {
        return -1;
    }
    x->imag = 0.0;
    return 0;
}

/* An unsigned item: an int, or what __index__ turns into one. */
static int
array_parse_unsigned(PyValueBorrow v, unsigned long long *x, bool long_long)
{
    PyValue index = PyValue_NULL;
    if (!PyValue_IsInlineInt(v) &&
        !(PyValue_IsObject(v) && PyLong_Check(PyValue_AsKnownObjectBorrow(v))))
    {
        index = _PyValue_Index(v);
        if (PyValue_IsNull(index)) {
            return -1;
        }
        v = PyValue_Borrow(index);
    }
    unsigned long long r;
    if (long_long) {
        r = _PyValue_IntAsUnsignedLongLong(v);
    }
    else {
        r = _PyValue_IntAsUnsignedLong(v);
    }
    PyValue_XCLOSE(index);
    if (r == (unsigned long long)-1 && PyErr_Occurred()) {
        return -1;
    }
    *x = r;
    return 0;
}

static PyValue
b_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((signed char *)ap->ob_item)[i]);
}

static int
b_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long x;
    /* PyArg_Parse's 'b' formatter is for an unsigned char, therefore
       must use the next size up that is signed ('h') and manually do
       the overflow checking */
    if (array_parse_long(v, SHRT_MIN, SHRT_MAX, "signed short integer",
                         &x) < 0)
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (x < -128) {
        PyErr_SetString(PyExc_OverflowError,
            "signed char is less than minimum");
        return -1;
    }
    else if (x > 127) {
        PyErr_SetString(PyExc_OverflowError,
            "signed char is greater than maximum");
        return -1;
    }
    if (i >= 0)
        ((char *)ap->ob_item)[i] = (char)x;
    return 0;
}

static PyValue
BB_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((unsigned char *)ap->ob_item)[i]);
}

static int
BB_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long x;
    /* 'B' == unsigned char, maps to PyArg_Parse's 'b' formatter */
    if (array_parse_long(v, 0, UCHAR_MAX, "unsigned byte integer", &x) < 0)
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
        ((unsigned char *)ap->ob_item)[i] = (unsigned char)x;
    return 0;
}

static PyValue
w_getitem(arrayobject *ap, Py_ssize_t i)
{
    return _PyValue_FromObjectResult(
        PyUnicode_FromOrdinal(((Py_UCS4 *) ap->ob_item)[i]));
}

static int
w_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    if (!PyValue_IsObject(v) ||
        !PyUnicode_Check(PyValue_AsKnownObjectBorrow(v))) {
        PyErr_Format(PyExc_TypeError,
                     "array item must be a unicode character, not %vT",
                     v);
        return -1;
    }
    PyObject *s = PyValue_AsKnownObjectBorrow(v);

    if (PyUnicode_GET_LENGTH(s) != 1) {
        PyErr_Format(PyExc_TypeError,
                     "array item must be a unicode character, "
                     "not a string of length %zd",
                     PyUnicode_GET_LENGTH(s));
        return -1;
    }

    if (i >= 0) {
        ((Py_UCS4 *)ap->ob_item)[i] = PyUnicode_READ_CHAR(s, 0);
    }
    return 0;
}

static PyValue
h_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((short *)ap->ob_item)[i]);
}


static int
h_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long x;
    /* 'h' == signed short, maps to PyArg_Parse's 'h' formatter */
    if (array_parse_long(v, SHRT_MIN, SHRT_MAX, "signed short integer",
                         &x) < 0)
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
                 ((short *)ap->ob_item)[i] = (short)x;
    return 0;
}

static PyValue
HH_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((unsigned short *)ap->ob_item)[i]);
}

static int
HH_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long x;
    /* PyArg_Parse's 'h' formatter is for a signed short, therefore
       must use the next size up and manually do the overflow checking */
    if (array_parse_long(v, INT_MIN, INT_MAX, "signed integer", &x) < 0)
        return -1;
    else if (x < 0) {
        PyErr_SetString(PyExc_OverflowError,
            "unsigned short is less than minimum");
        return -1;
    }
    else if (x > USHRT_MAX) {
        PyErr_SetString(PyExc_OverflowError,
            "unsigned short is greater than maximum");
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
        ((short *)ap->ob_item)[i] = (short)x;
    return 0;
}

static PyValue
i_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((int *)ap->ob_item)[i]);
}

static int
i_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long x;
    /* 'i' == signed int, maps to PyArg_Parse's 'i' formatter */
    if (array_parse_long(v, INT_MIN, INT_MAX, "signed integer", &x) < 0)
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
                 ((int *)ap->ob_item)[i] = (int)x;
    return 0;
}

static PyValue
II_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromUInt64(((unsigned int *)ap->ob_item)[i]);
}

static int
II_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    unsigned long long x;

    if (array_parse_unsigned(v, &x, false) < 0) {
        return -1;
    }
    if (x > UINT_MAX) {
        PyErr_SetString(PyExc_OverflowError,
                        "unsigned int is greater than maximum");
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
        ((unsigned int *)ap->ob_item)[i] = (unsigned int)x;
    return 0;
}

static PyValue
l_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((long *)ap->ob_item)[i]);
}

static int
l_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long x = _PyValue_AsLong(v);
    if (x == -1 && PyErr_Occurred())
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
                 ((long *)ap->ob_item)[i] = x;
    return 0;
}

static PyValue
LL_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromUInt64(((unsigned long *)ap->ob_item)[i]);
}

static int
LL_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    unsigned long long x;

    if (array_parse_unsigned(v, &x, false) < 0) {
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
        ((unsigned long *)ap->ob_item)[i] = (unsigned long)x;
    return 0;
}

static PyValue
q_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromInt64(((long long *)ap->ob_item)[i]);
}

static int
q_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    long long x = _PyValue_AsLongLong(v);
    if (x == -1 && PyErr_Occurred())
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
        ((long long *)ap->ob_item)[i] = x;
    return 0;
}

static PyValue
QQ_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromUInt64(((unsigned long long *)ap->ob_item)[i]);
}

static int
QQ_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    unsigned long long x;

    if (array_parse_unsigned(v, &x, true) < 0) {
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
        ((unsigned long long *)ap->ob_item)[i] = x;
    return 0;
}

static PyValue
e_getitem(arrayobject *ap, Py_ssize_t i)
{
    double x = PyFloat_Unpack2(ap->ob_item + sizeof(short)*i,
                               PY_LITTLE_ENDIAN);

    return PyValue_FromStoredDouble(x);
}

static int
e_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    double x;
    if (array_parse_double(v, &x) < 0) {
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0) {
        return PyFloat_Pack2(x, ap->ob_item + sizeof(short)*i,
                             PY_LITTLE_ENDIAN);
    }
    return 0;
}

static PyValue
f_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromStoredDouble((double) ((float *)ap->ob_item)[i]);
}

static int
f_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    double x;
    if (array_parse_double(v, &x) < 0)
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0) {
        return PyFloat_Pack4(x, ap->ob_item + sizeof(float)*i,
                             PY_LITTLE_ENDIAN);
    }
    return 0;
}

static PyValue
d_getitem(arrayobject *ap, Py_ssize_t i)
{
    return PyValue_FromStoredDouble(((double *)ap->ob_item)[i]);
}

static int
d_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    double x;
    if (array_parse_double(v, &x) < 0)
        return -1;

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0)
                 ((double *)ap->ob_item)[i] = x;
    return 0;
}

static PyValue
cf_getitem(arrayobject *ap, Py_ssize_t i)
{
    float f[2];

    memcpy(&f, ap->ob_item + i*sizeof(f), sizeof(f));
    return _PyValue_FromObjectResult(PyComplex_FromDoubles(f[0], f[1]));
}

static int
cf_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    Py_complex x;

    if (array_parse_complex(v, &x) < 0) {
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    if (i >= 0) {
        char f[8];
        int ret = PyFloat_Pack4(x.real, f, PY_LITTLE_ENDIAN);

        if (ret) {
            return ret;
        }
        ret = PyFloat_Pack4(x.imag, f + sizeof(float), PY_LITTLE_ENDIAN);
        if (!ret) {
            memcpy(ap->ob_item + i*sizeof(f), &f, sizeof(f));
        }
        return ret;
    }
    return 0;
}

static PyValue
cd_getitem(arrayobject *ap, Py_ssize_t i)
{
    double f[2];

    memcpy(&f, ap->ob_item + i*sizeof(f), sizeof(f));
    return _PyValue_FromObjectResult(PyComplex_FromDoubles(f[0], f[1]));
}

static int
cd_setitem(arrayobject *ap, Py_ssize_t i, PyValueBorrow v)
{
    Py_complex x;
    double f[2];

    if (array_parse_complex(v, &x) < 0) {
        return -1;
    }

    CHECK_ARRAY_BOUNDS(ap, i);

    f[0] = x.real;
    f[1] = x.imag;
    if (i >= 0) {
        memcpy(ap->ob_item + i*sizeof(f), &f, sizeof(f));
    }
    return 0;
}

#define DEFINE_COMPAREITEMS(code, type) \
    static int \
    code##_compareitems(const void *lhs, const void *rhs, Py_ssize_t length) \
    { \
        const type *a = lhs, *b = rhs; \
        for (Py_ssize_t i = 0; i < length; ++i) \
            if (a[i] != b[i]) \
                return a[i] < b[i] ? -1 : 1; \
        return 0; \
    }

DEFINE_COMPAREITEMS(b, signed char)
DEFINE_COMPAREITEMS(BB, unsigned char)
DEFINE_COMPAREITEMS(w, Py_UCS4)
DEFINE_COMPAREITEMS(h, short)
DEFINE_COMPAREITEMS(HH, unsigned short)
DEFINE_COMPAREITEMS(i, int)
DEFINE_COMPAREITEMS(II, unsigned int)
DEFINE_COMPAREITEMS(l, long)
DEFINE_COMPAREITEMS(LL, unsigned long)
DEFINE_COMPAREITEMS(q, long long)
DEFINE_COMPAREITEMS(QQ, unsigned long long)

/* Description of types.
 *
 * Don't forget to update typecode_to_mformat_code() if you add a new
 * typecode.
 */
static const struct arraydescr descriptors[] = {
    {"b", 1, b_getitem, b_setitem, b_compareitems, 1, 1},
    {"B", 1, BB_getitem, BB_setitem, BB_compareitems, 1, 0},
    {"w", sizeof(Py_UCS4), w_getitem, w_setitem, w_compareitems, 0, 0,},
    {"h", sizeof(short), h_getitem, h_setitem, h_compareitems, 1, 1},
    {"H", sizeof(short), HH_getitem, HH_setitem, HH_compareitems, 1, 0},
    {"i", sizeof(int), i_getitem, i_setitem, i_compareitems, 1, 1},
    {"I", sizeof(int), II_getitem, II_setitem, II_compareitems, 1, 0},
    {"l", sizeof(long), l_getitem, l_setitem, l_compareitems, 1, 1},
    {"L", sizeof(long), LL_getitem, LL_setitem, LL_compareitems, 1, 0},
    {"q", sizeof(long long), q_getitem, q_setitem, q_compareitems, 1, 1},
    {"Q", sizeof(long long), QQ_getitem, QQ_setitem, QQ_compareitems, 1, 0},
    {"e", sizeof(short), e_getitem, e_setitem, NULL, 0, 0},
    {"f", sizeof(float), f_getitem, f_setitem, NULL, 0, 0},
    {"d", sizeof(double), d_getitem, d_setitem, NULL, 0, 0},
    {"Zf", 2*sizeof(float), cf_getitem, cf_setitem, NULL, 0, 0},
    {"Zd", 2*sizeof(double), cd_getitem, cd_setitem, NULL, 0, 0},
    {"", 0, 0, 0, 0, 0, 0} /* Sentinel */
};

/****************************************************************************
Implementations of array object methods.
****************************************************************************/
/*[clinic input]
class array.array "arrayobject *" "ArrayType"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=a5c29edf59f176a3]*/

static PyObject *
newarrayobject_untracked(PyTypeObject *type, Py_ssize_t size,
                         const struct arraydescr *descr)
{
    arrayobject *op;
    size_t nbytes;

    if (size < 0) {
        PyErr_BadInternalCall();
        return NULL;
    }

    /* Check for overflow */
    if (size > PY_SSIZE_T_MAX / descr->itemsize) {
        return PyErr_NoMemory();
    }
    nbytes = size * descr->itemsize;
    op = (arrayobject *) _PyType_AllocNoTrack(type, 0);
    if (op == NULL) {
        return NULL;
    }
    op->ob_descr = descr;
    op->allocated = size;
    op->weakreflist = NULL;
    Py_SET_SIZE(op, size);
    if (size <= 0) {
        op->ob_item = NULL;
    }
    else {
        op->ob_item = PyMem_NEW(char, nbytes);
        if (op->ob_item == NULL) {
            Py_DECREF(op);
            return PyErr_NoMemory();
        }
    }
    op->ob_exports = 0;
    return (PyObject *) op;
}

static PyObject *
newarrayobject(PyTypeObject *type, Py_ssize_t size, const struct arraydescr *descr)
{
    PyObject *op = newarrayobject_untracked(type, size, descr);
    if (op != NULL) {
        _PyObject_GC_TRACK(op);
    }
    return op;
}

static PyValue
getarrayitem(PyObject *op, Py_ssize_t i)
{
#ifndef NDEBUG
    array_state *state = find_array_state_by_type(Py_TYPE(op));
    assert(array_Check(op, state));
#endif
    arrayobject *ap;
    ap = (arrayobject *)op;
    assert(i>=0 && i<Py_SIZE(ap));
    return (*ap->ob_descr->getitem)(ap, i);
}

static int
ins1(arrayobject *self, Py_ssize_t where, PyValueBorrow v)
{
    char *items;
    Py_ssize_t n = Py_SIZE(self);
    if (PyValue_IsNull(v)) {
        PyErr_BadInternalCall();
        return -1;
    }
    if ((*self->ob_descr->setitem)(self, -1, v) < 0)
        return -1;

    if (array_resize(self, n+1) == -1)
        return -1;
    items = self->ob_item;
    if (where < 0) {
        where += n;
        if (where < 0)
            where = 0;
    }
    if (where > n)
        where = n;
    /* appends don't need to call memmove() */
    if (where != n)
        memmove(items + (where+1)*self->ob_descr->itemsize,
            items + where*self->ob_descr->itemsize,
            (n-where)*self->ob_descr->itemsize);
    return (*self->ob_descr->setitem)(self, where, v);
}

/* Methods */
static void
array_dealloc(PyObject *op)
{
    PyTypeObject *tp = Py_TYPE(op);
    PyObject_GC_UnTrack(op);

    arrayobject *self = arrayobject_CAST(op);
    FT_CLEAR_WEAKREFS(op, self->weakreflist);
    if (self->ob_item != NULL) {
        PyMem_Free(self->ob_item);
    }
    tp->tp_free(op);
    Py_DECREF(tp);
}

static PyObject *
array_richcompare(PyObject *v, PyObject *w, int op)
{
    array_state *state = find_array_state_by_type(Py_TYPE(v));
    arrayobject *va, *wa;
    PyValue vi = PyValue_NULL;
    PyValue wi = PyValue_NULL;
    Py_ssize_t i, k;
    PyObject *res;

    if (!array_Check(v, state) || !array_Check(w, state))
        Py_RETURN_NOTIMPLEMENTED;

    va = (arrayobject *)v;
    wa = (arrayobject *)w;

    if (Py_SIZE(va) != Py_SIZE(wa) && (op == Py_EQ || op == Py_NE)) {
        /* Shortcut: if the lengths differ, the arrays differ */
        if (op == Py_EQ)
            res = Py_False;
        else
            res = Py_True;
        return Py_NewRef(res);
    }

    if (va->ob_descr == wa->ob_descr && va->ob_descr->compareitems != NULL) {
        /* Fast path:
           arrays with same types can have their buffers compared directly */
        Py_ssize_t common_length = Py_MIN(Py_SIZE(va), Py_SIZE(wa));
        int result = va->ob_descr->compareitems(va->ob_item, wa->ob_item,
                                                common_length);
        if (result == 0)
            goto compare_sizes;

        int cmp;
        switch (op) {
        case Py_LT: cmp = result < 0; break;
        case Py_LE: cmp = result <= 0; break;
        case Py_EQ: cmp = result == 0; break;
        case Py_NE: cmp = result != 0; break;
        case Py_GT: cmp = result > 0; break;
        case Py_GE: cmp = result >= 0; break;
        default: return NULL; /* cannot happen */
        }
        PyObject *res = cmp ? Py_True : Py_False;
        return Py_NewRef(res);
    }


    /* Search for the first index where items are different */
    k = 1;
    for (i = 0; i < Py_SIZE(va) && i < Py_SIZE(wa); i++) {
        vi = getarrayitem(v, i);
        if (PyValue_IsNull(vi)) {
            return NULL;
        }
        wi = getarrayitem(w, i);
        if (PyValue_IsNull(wi)) {
            PyValue_CLOSE(vi);
            return NULL;
        }
        k = _PyValue_RichCompareBool(vi, wi, Py_EQ);
        if (k == 0)
            break; /* Keeping vi and wi alive! */
        PyValue_CLOSE(vi);
        PyValue_CLOSE(wi);
        if (k < 0)
            return NULL;
    }

    if (k) {
        /* No more items to compare -- compare sizes */
        compare_sizes: ;
        Py_ssize_t vs = Py_SIZE(va);
        Py_ssize_t ws = Py_SIZE(wa);
        int cmp;
        switch (op) {
        case Py_LT: cmp = vs <  ws; break;
        case Py_LE: cmp = vs <= ws; break;
        /* If the lengths were not equal,
           the earlier fast-path check would have caught that. */
        case Py_EQ: assert(vs == ws); cmp = 1; break;
        case Py_NE: assert(vs == ws); cmp = 0; break;
        case Py_GT: cmp = vs >  ws; break;
        case Py_GE: cmp = vs >= ws; break;
        default: return NULL; /* cannot happen */
        }
        if (cmp)
            res = Py_True;
        else
            res = Py_False;
        return Py_NewRef(res);
    }

    /* We have an item that differs.  First, shortcuts for EQ/NE */
    if (op == Py_EQ) {
        res = Py_NewRef(Py_False);
    }
    else if (op == Py_NE) {
        res = Py_NewRef(Py_True);
    }
    else {
        /* Compare the final item again using the proper operator */
        PyValue cmp_value = _PyValue_RichCompare(vi, wi, op);
        if (PyValue_IsNull(cmp_value)) {
            res = NULL;
        }
        else {
            res = _PyValue_AsObjectAt(cmp_value, BOX_SITE_COMPARE);
            PyValue_CLOSE(cmp_value);
        }
    }
    PyValue_CLOSE(vi);
    PyValue_CLOSE(wi);
    return res;
}

static Py_ssize_t
array_length(PyObject *op)
{
    return Py_SIZE(op);
}

static PyValue
array_item_value(PyObject *op, Py_ssize_t i)
{
    if (i < 0 || i >= Py_SIZE(op)) {
        PyErr_SetString(PyExc_IndexError, "array index out of range");
        return PyValue_NULL;
    }
    return getarrayitem(op, i);
}

_Py_VALUE_THUNK_ITEM(array_item, array_item_value)

static PyObject *
array_slice(arrayobject *a, Py_ssize_t ilow, Py_ssize_t ihigh)
{
    array_state *state = find_array_state_by_type(Py_TYPE(a));
    arrayobject *np;

    if (ilow < 0)
        ilow = 0;
    else if (ilow > Py_SIZE(a))
        ilow = Py_SIZE(a);
    if (ihigh < 0)
        ihigh = 0;
    if (ihigh < ilow)
        ihigh = ilow;
    else if (ihigh > Py_SIZE(a))
        ihigh = Py_SIZE(a);
    np = (arrayobject *) newarrayobject_untracked(state->ArrayType, ihigh - ilow, a->ob_descr);
    if (np == NULL)
        return NULL;
    if (ihigh > ilow) {
        memcpy(np->ob_item, a->ob_item + ilow * a->ob_descr->itemsize,
               (ihigh-ilow) * a->ob_descr->itemsize);
    }
    _PyObject_GC_TRACK(np);
    return (PyObject *)np;
}

/*[clinic input]
array.array.clear

Remove all items from the array.
[clinic start generated code]*/

static PyValue
array_array_clear_impl(arrayobject *self)
/*[clinic end generated code: output=1d122f62ba657f95 input=5dffa30e94e717a4]*/
{
    if (array_resize(self, 0) == -1) {
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
array.array.__copy__

Return a copy of the array.
[clinic start generated code]*/

static PyValue
array_array___copy___impl(arrayobject *self)
/*[clinic end generated code: output=5b7ce610192f3910 input=ad1ee5b086965f09]*/
{
    return _PyValue_FromObjectResult(array_slice(self, 0, Py_SIZE(self)));
}

/*[clinic input]
array.array.__deepcopy__

    unused: object
    /

Return a copy of the array.
[clinic start generated code]*/

static PyValue
array_array___deepcopy___impl(arrayobject *self, PyValueBorrow unused)
/*[clinic end generated code: output=f386a91b47468505 input=2405ecb4933748c4]*/
{
    return array_array___copy___impl(self);
}

static PyObject *
array_concat(PyObject *op, PyObject *bb)
{
    arrayobject *a = arrayobject_CAST(op);
    array_state *state = find_array_state_by_type(Py_TYPE(a));
    Py_ssize_t size;
    arrayobject *np;
    if (!array_Check(bb, state)) {
        PyErr_Format(PyExc_TypeError,
             "can only append array (not \"%.200s\") to array",
                 Py_TYPE(bb)->tp_name);
        return NULL;
    }
#define b ((arrayobject *)bb)
    if (a->ob_descr != b->ob_descr) {
        PyErr_BadArgument();
        return NULL;
    }
    if (Py_SIZE(a) > PY_SSIZE_T_MAX - Py_SIZE(b)) {
        return PyErr_NoMemory();
    }
    size = Py_SIZE(a) + Py_SIZE(b);
    np = (arrayobject *) newarrayobject_untracked(state->ArrayType, size, a->ob_descr);
    if (np == NULL) {
        return NULL;
    }
    if (Py_SIZE(a) > 0) {
        memcpy(np->ob_item, a->ob_item, Py_SIZE(a)*a->ob_descr->itemsize);
    }
    if (Py_SIZE(b) > 0) {
        memcpy(np->ob_item + Py_SIZE(a)*a->ob_descr->itemsize,
               b->ob_item, Py_SIZE(b)*b->ob_descr->itemsize);
    }
    _PyObject_GC_TRACK(np);
    return (PyObject *)np;
#undef b
}

static PyObject *
array_repeat(PyObject *op, Py_ssize_t n)
{
    arrayobject *a = arrayobject_CAST(op);
    array_state *state = find_array_state_by_type(Py_TYPE(a));

    if (n < 0)
        n = 0;
    const Py_ssize_t array_length = Py_SIZE(a);
    if ((array_length != 0) && (n > PY_SSIZE_T_MAX / array_length)) {
        return PyErr_NoMemory();
    }
    Py_ssize_t size = array_length * n;
    arrayobject* np = (arrayobject *) newarrayobject_untracked(state->ArrayType, size, a->ob_descr);
    if (np == NULL)
        return NULL;
    if (size == 0) {
        _PyObject_GC_TRACK(np);
        return (PyObject *)np;
    }

    const Py_ssize_t oldbytes = array_length * a->ob_descr->itemsize;
    const Py_ssize_t newbytes = oldbytes * n;
    _PyBytes_RepeatBuffer(np->ob_item, newbytes, a->ob_item, oldbytes);

    _PyObject_GC_TRACK(np);
    return (PyObject *)np;
}

static int
array_del_slice(arrayobject *a, Py_ssize_t ilow, Py_ssize_t ihigh)
{
    char *item;
    Py_ssize_t d; /* Change in size */
    if (ilow < 0)
        ilow = 0;
    else if (ilow > Py_SIZE(a))
        ilow = Py_SIZE(a);
    if (ihigh < 0)
        ihigh = 0;
    if (ihigh < ilow)
        ihigh = ilow;
    else if (ihigh > Py_SIZE(a))
        ihigh = Py_SIZE(a);
    item = a->ob_item;
    d = ihigh-ilow;
    /* Issue #4509: If the array has exported buffers and the slice
       assignment would change the size of the array, fail early to make
       sure we don't modify it. */
    if (d != 0 && a->ob_exports > 0) {
        PyErr_SetString(PyExc_BufferError,
            "cannot resize an array that is exporting buffers");
        return -1;
    }
    if (d > 0) { /* Delete d items */
        memmove(item + (ihigh-d)*a->ob_descr->itemsize,
            item + ihigh*a->ob_descr->itemsize,
            (Py_SIZE(a)-ihigh)*a->ob_descr->itemsize);
        if (array_resize(a, Py_SIZE(a) - d) == -1)
            return -1;
    }
    return 0;
}

static int
array_ass_item_value(PyObject *op, Py_ssize_t i, PyValueBorrow v)
{
    arrayobject *a = arrayobject_CAST(op);
    if (i < 0 || i >= Py_SIZE(a)) {
        PyErr_SetString(PyExc_IndexError,
                         "array assignment index out of range");
        return -1;
    }
    if (PyValue_IsNull(v))
        return array_del_slice(a, i, i+1);
    return (*a->ob_descr->setitem)(a, i, v);
}

_Py_VALUE_THUNK_ASSITEM(array_ass_item, array_ass_item_value)

static int
setarrayitem(PyObject *a, Py_ssize_t i, PyValueBorrow v)
{
#ifndef NDEBUG
    array_state *state = find_array_state_by_type(Py_TYPE(a));
    assert(array_Check(a, state));
#endif
    return array_ass_item_value(a, i, v);
}

static int
array_iter_extend(arrayobject *self, PyObject *bb)
{
    PyObject *it;

    it = _PyValue_GetIter(PyValue_FromObjectBorrow(bb));
    if (it == NULL)
        return -1;

    for (;;) {
        _PyStatusValue next = _PyValue_IterNext(it);
        if (next.status < 0) {
            Py_DECREF(it);
            return -1;
        }
        if (next.status == 0) {
            break;
        }
        int res = ins1(self, Py_SIZE(self), PyValue_Borrow(next.value));
        _PyValue_XCloseDraining(next.value);
        if (res != 0) {
            Py_DECREF(it);
            return -1;
        }
    }
    Py_DECREF(it);
    return 0;
}

static int
array_do_extend(array_state *state, arrayobject *self, PyObject *bb)
{
    Py_ssize_t size, oldsize, bbsize;

    if (!array_Check(bb, state))
        return array_iter_extend(self, bb);
#define b ((arrayobject *)bb)
    if (self->ob_descr != b->ob_descr) {
        PyErr_SetString(PyExc_TypeError,
                     "can only extend with array of same kind");
        return -1;
    }
    if ((Py_SIZE(self) > PY_SSIZE_T_MAX - Py_SIZE(b)) ||
        ((Py_SIZE(self) + Py_SIZE(b)) > PY_SSIZE_T_MAX / self->ob_descr->itemsize)) {
        PyErr_NoMemory();
        return -1;
    }
    oldsize = Py_SIZE(self);
    /* Get the size of bb before resizing the array since bb could be self. */
    bbsize = Py_SIZE(bb);
    size = oldsize + Py_SIZE(b);
    if (array_resize(self, size) == -1)
        return -1;
    if (bbsize > 0) {
        memcpy(self->ob_item + oldsize * self->ob_descr->itemsize,
            b->ob_item, bbsize * b->ob_descr->itemsize);
    }

    return 0;
#undef b
}

static PyObject *
array_inplace_concat(PyObject *op, PyObject *bb)
{
    arrayobject *self = arrayobject_CAST(op);
    array_state *state = find_array_state_by_type(Py_TYPE(self));

    if (!array_Check(bb, state)) {
        PyErr_Format(PyExc_TypeError,
            "can only extend array with array (not \"%.200s\")",
            Py_TYPE(bb)->tp_name);
        return NULL;
    }
    if (array_do_extend(state, self, bb) == -1)
        return NULL;
    return Py_NewRef(self);
}

static PyObject *
array_inplace_repeat(PyObject *op, Py_ssize_t n)
{
    arrayobject *self = arrayobject_CAST(op);
    const Py_ssize_t array_size = Py_SIZE(self);

    if (array_size > 0 && n != 1 ) {
        if (n < 0)
            n = 0;
        if ((self->ob_descr->itemsize != 0) &&
            (array_size > PY_SSIZE_T_MAX / self->ob_descr->itemsize)) {
            return PyErr_NoMemory();
        }
        Py_ssize_t size = array_size * self->ob_descr->itemsize;
        if (n > 0 && size > PY_SSIZE_T_MAX / n) {
            return PyErr_NoMemory();
        }
        if (array_resize(self, n * array_size) == -1)
            return NULL;

        _PyBytes_RepeatBuffer(self->ob_item, n*size, self->ob_item, size);
    }
    return Py_NewRef(self);
}


static PyValue
ins(arrayobject *self, Py_ssize_t where, PyValueBorrow v)
{
    int res = ins1(self, where, v);
    if (res != 0)
        return PyValue_NULL;
    return PyValue_None;
}

/*[clinic input]
array.array.count

    v: object
    /

Return number of occurrences of v in the array.
[clinic start generated code]*/

static PyValue
array_array_count_impl(arrayobject *self, PyValueBorrow v)
/*[clinic end generated code: output=d9c5c8a554eb2461 input=d9bce9d65e39d1f5]*/
{
    Py_ssize_t count = 0;
    Py_ssize_t i;

    for (i = 0; i < Py_SIZE(self); i++) {
        PyValue selfi;
        int cmp;

        selfi = getarrayitem((PyObject *)self, i);
        if (PyValue_IsNull(selfi))
            return PyValue_NULL;
        cmp = _PyValue_RichCompareBool(selfi, v, Py_EQ);
        PyValue_CLOSE(selfi);
        if (cmp > 0)
            count++;
        else if (cmp < 0)
            return PyValue_NULL;
    }
    return PyValue_FromInt64(count);
}


/*[clinic input]
array.array.index

    v: object
    start: slice_index(accept={int}) = 0
    stop: slice_index(accept={int}, c_default="PY_SSIZE_T_MAX") = sys.maxsize
    /

Return index of first occurrence of v in the array.

Raise ValueError if the value is not present.
[clinic start generated code]*/

static PyValue
array_array_index_impl(arrayobject *self, PyValueBorrow v, Py_ssize_t start,
                       Py_ssize_t stop)
/*[clinic end generated code: output=992fab7e451a137a input=089dff7baa7e5a7e]*/
{
    if (start < 0) {
        start += Py_SIZE(self);
        if (start < 0) {
            start = 0;
        }
    }
    if (stop < 0) {
        stop += Py_SIZE(self);
    }
    // Use Py_SIZE() for every iteration in case the array is mutated
    // during PyObject_RichCompareBool()
    for (Py_ssize_t i = start; i < stop && i < Py_SIZE(self); i++) {
        PyValue selfi;
        int cmp;

        selfi = getarrayitem((PyObject *)self, i);
        if (PyValue_IsNull(selfi))
            return PyValue_NULL;
        cmp = _PyValue_RichCompareBool(selfi, v, Py_EQ);
        PyValue_CLOSE(selfi);
        if (cmp > 0) {
            return PyValue_FromInt64(i);
        }
        else if (cmp < 0)
            return PyValue_NULL;
    }
    PyErr_SetString(PyExc_ValueError, "array.index(x): x not in array");
    return PyValue_NULL;
}

static int
array_contains_value(PyObject *self, PyValueBorrow v)
{
    Py_ssize_t i;
    int cmp;

    for (i = 0, cmp = 0 ; cmp == 0 && i < Py_SIZE(self); i++) {
        PyValue selfi = getarrayitem(self, i);
        if (PyValue_IsNull(selfi))
            return -1;
        cmp = _PyValue_RichCompareBool(selfi, v, Py_EQ);
        PyValue_CLOSE(selfi);
    }
    return cmp;
}

_Py_VALUE_THUNK_CONTAINS(array_contains, array_contains_value)

/*[clinic input]
array.array.remove

    v: object
    /

Remove the first occurrence of v in the array.
[clinic start generated code]*/

static PyValue
array_array_remove_impl(arrayobject *self, PyValueBorrow v)
/*[clinic end generated code: output=319ffcbe283d4593 input=0b1e5aed25590027]*/
{
    Py_ssize_t i;

    for (i = 0; i < Py_SIZE(self); i++) {
        PyValue selfi;
        int cmp;

        selfi = getarrayitem((PyObject *)self, i);
        if (PyValue_IsNull(selfi))
            return PyValue_NULL;
        cmp = _PyValue_RichCompareBool(selfi, v, Py_EQ);
        PyValue_CLOSE(selfi);
        if (cmp > 0) {
            if (array_del_slice(self, i, i+1) != 0)
                return PyValue_NULL;
            return PyValue_None;
        }
        else if (cmp < 0)
            return PyValue_NULL;
    }
    PyErr_SetString(PyExc_ValueError, "array.remove(x): x not in array");
    return PyValue_NULL;
}

/*[clinic input]
array.array.pop

    i: Py_ssize_t = -1
    /

Return the i-th element and delete it from the array.

i defaults to -1.
[clinic start generated code]*/

static PyValue
array_array_pop_impl(arrayobject *self, Py_ssize_t i)
/*[clinic end generated code: output=74de89d29f84a072 input=8e5feb4c1a11cd44]*/
{
    PyValue v;

    if (Py_SIZE(self) == 0) {
        /* Special-case most common failure cause */
        PyErr_SetString(PyExc_IndexError, "pop from empty array");
        return PyValue_NULL;
    }
    if (i < 0)
        i += Py_SIZE(self);
    if (i < 0 || i >= Py_SIZE(self)) {
        PyErr_SetString(PyExc_IndexError, "pop index out of range");
        return PyValue_NULL;
    }
    v = getarrayitem((PyObject *)self, i);
    if (PyValue_IsNull(v))
        return PyValue_NULL;
    if (array_del_slice(self, i, i+1) != 0) {
        PyValue_CLOSE(v);
        return PyValue_NULL;
    }
    return v;
}

/*[clinic input]
array.array.extend

    cls: defining_class
    bb: object
    /

Append items to the end of the array.
[clinic start generated code]*/

static PyValue
array_array_extend_impl(arrayobject *self, PyTypeObject *cls,
                        PyValueBorrow bb)
/*[clinic end generated code: output=e86d41bf73867cfc input=8eb6817ec4d2cb62]*/
{
    array_state *state = get_array_state_by_class(cls);

    PyObject *bbo = _PyValue_AsObjectAt(bb, BOX_SITE_PARSER);
    if (bbo == NULL) {
        return PyValue_NULL;
    }
    int res = array_do_extend(state, self, bbo);
    Py_DECREF(bbo);
    if (res == -1)
        return PyValue_NULL;
    return PyValue_None;
}

/*[clinic input]
array.array.insert

    i: Py_ssize_t
    v: object
    /

Insert a new item v into the array before position i.
[clinic start generated code]*/

static PyValue
array_array_insert_impl(arrayobject *self, Py_ssize_t i, PyValueBorrow v)
/*[clinic end generated code: output=86fa06eaddd0e008 input=5577d1b4383e9313]*/
{
    return ins(self, i, v);
}

/*[clinic input]
@permit_long_summary
array.array.buffer_info

Return a tuple (address, length) giving the current memory address and the length in items of the buffer used to hold array's contents.

The length should be multiplied by the itemsize attribute to
calculate the buffer length in bytes.
[clinic start generated code]*/

static PyValue
array_array_buffer_info_impl(arrayobject *self)
/*[clinic end generated code: output=026275c9d6f940a5 input=c2771b9f6a8e1c86]*/
{
    PyObject* item1 = PyLong_FromVoidPtr(self->ob_item);
    if (item1 == NULL) {
        return PyValue_NULL;
    }
    PyObject* item2 = PyLong_FromSsize_t(Py_SIZE(self));
    if (item2 == NULL) {
        Py_DECREF(item1);
        return PyValue_NULL;
    }

    return _PyValue_FromObjectResult(_PyTuple_FromPairTakeValue(PyValue_PrepareOwned(item1), PyValue_PrepareOwned(item2)));
}

/*[clinic input]
array.array.append

    v: object
    /

Append new value v to the end of the array.
[clinic start generated code]*/

static PyValue
array_array_append_impl(arrayobject *self, PyValueBorrow v)
/*[clinic end generated code: output=2ce4a2152974270d input=0b98d9d78e78f0fa]*/
{
    return ins(self, Py_SIZE(self), v);
}

/*[clinic input]
array.array.byteswap

Byteswap all items of the array.

If the items in the array are not 1, 2, 4, 8 or 16 bytes in size,
RuntimeError is raised.  Note, that for complex types the order of
components (the real part, followed by imaginary part) is preserved.
[clinic start generated code]*/

static PyValue
array_array_byteswap_impl(arrayobject *self)
/*[clinic end generated code: output=941650f85c3122c2 input=8732f800e1b47bac]*/
{
    char *p;
    Py_ssize_t i;

    switch (self->ob_descr->itemsize) {
    case 1:
        break;
    case 2:
        for (p = self->ob_item, i = Py_SIZE(self); --i >= 0; p += 2) {
            char p0 = p[0];
            p[0] = p[1];
            p[1] = p0;
        }
        break;
    case 4:
        for (p = self->ob_item, i = Py_SIZE(self); --i >= 0; p += 4) {
            char p0 = p[0];
            char p1 = p[1];
            p[0] = p[3];
            p[1] = p[2];
            p[2] = p1;
            p[3] = p0;
        }
        break;
    case 8:
        if (strcmp(self->ob_descr->typecode, "Zf") != 0) {
            for (p = self->ob_item, i = Py_SIZE(self); --i >= 0; p += 8) {
                char p0 = p[0];
                char p1 = p[1];
                char p2 = p[2];
                char p3 = p[3];
                p[0] = p[7];
                p[1] = p[6];
                p[2] = p[5];
                p[3] = p[4];
                p[4] = p3;
                p[5] = p2;
                p[6] = p1;
                p[7] = p0;
            }
        }
        else {
            for (p = self->ob_item, i = Py_SIZE(self); --i >= 0; p += 8) {
                char t0 = p[0];
                char t1 = p[1];
                p[0] = p[3];
                p[1] = p[2];
                p[2] = t1;
                p[3] = t0;
                t0 = p[4];
                t1 = p[5];
                p[4] = p[7];
                p[5] = p[6];
                p[6] = t1;
                p[7] = t0;
            }
        }
        break;
    case 16:
        assert(strcmp(self->ob_descr->typecode, "Zd") == 0);
        for (p = self->ob_item, i = Py_SIZE(self); --i >= 0; p += 16) {
            char t0 = p[0];
            char t1 = p[1];
            char t2 = p[2];
            char t3 = p[3];
            p[0] = p[7];
            p[1] = p[6];
            p[2] = p[5];
            p[3] = p[4];
            p[4] = t3;
            p[5] = t2;
            p[6] = t1;
            p[7] = t0;
            t0 = p[8];
            t1 = p[9];
            t2 = p[10];
            t3 = p[11];
            p[8] = p[15];
            p[9] = p[14];
            p[10] = p[13];
            p[11] = p[12];
            p[12] = t3;
            p[13] = t2;
            p[14] = t1;
            p[15] = t0;
        }
        break;
    default:
        PyErr_SetString(PyExc_RuntimeError,
                   "don't know how to byteswap this array type");
        return PyValue_NULL;
    }
    return PyValue_None;
}

/*[clinic input]
array.array.reverse

Reverse the order of the items in the array.
[clinic start generated code]*/

static PyValue
array_array_reverse_impl(arrayobject *self)
/*[clinic end generated code: output=bdd6ce3a343e5b70 input=cd904f01b27d966a]*/
{
    Py_ssize_t itemsize = self->ob_descr->itemsize;
    char *p, *q;
    /* little buffer to hold items while swapping */
    char tmp[256];      /* 8 is probably enough -- but why skimp */
    assert((size_t)itemsize <= sizeof(tmp));

    if (Py_SIZE(self) > 1) {
        for (p = self->ob_item,
             q = self->ob_item + (Py_SIZE(self) - 1)*itemsize;
             p < q;
             p += itemsize, q -= itemsize) {
            /* memory areas guaranteed disjoint, so memcpy
             * is safe (& memmove may be slower).
             */
            memcpy(tmp, p, itemsize);
            memcpy(p, q, itemsize);
            memcpy(q, tmp, itemsize);
        }
    }

    return PyValue_None;
}

static PyObject *frombytes(arrayobject *self, Py_buffer *buffer);

/*[clinic input]
@permit_long_summary
array.array.fromfile

    cls: defining_class
    f: object
    n: Py_ssize_t(allow_negative=False)
    /

Read n objects from the file object f and append them to the end of the array.
[clinic start generated code]*/

static PyValue
array_array_fromfile_impl(arrayobject *self, PyTypeObject *cls,
                          PyValueBorrow f, Py_ssize_t n)
/*[clinic end generated code: output=b5d4f92baa8a0ea4 input=db46b06ac1b6de87]*/
{
    PyObject *b, *res;
    Py_ssize_t itemsize = self->ob_descr->itemsize;
    Py_ssize_t nbytes;
    int not_enough_bytes;

    if (n > PY_SSIZE_T_MAX / itemsize) {
        PyErr_NoMemory();
        return PyValue_NULL;
    }


    array_state *state = get_array_state_by_class(cls);
    assert(state != NULL);

    nbytes = n * itemsize;

    PyObject *fo = _PyValue_AsObjectAt(f, BOX_SITE_PARSER);
    if (fo == NULL)
        return PyValue_NULL;
    b = _PyObject_CallMethod(fo, state->str_read, "n", nbytes);
    Py_DECREF(fo);
    if (b == NULL)
        return PyValue_NULL;

    if (!PyBytes_Check(b)) {
        PyErr_SetString(PyExc_TypeError,
                        "read() didn't return bytes");
        Py_DECREF(b);
        return PyValue_NULL;
    }

    not_enough_bytes = (PyBytes_GET_SIZE(b) != nbytes);

    Py_buffer buffer;
    if (PyObject_GetBuffer(b, &buffer, PyBUF_SIMPLE) != 0) {
        Py_DECREF(b);
        return PyValue_NULL;
    }
    res = frombytes(self, &buffer);
    Py_DECREF(b);
    if (res == NULL)
        return PyValue_NULL;

    if (not_enough_bytes) {
        PyErr_SetString(PyExc_EOFError,
                        "read() didn't return enough bytes");
        Py_DECREF(res);
        return PyValue_NULL;
    }

    return _PyValue_FromObjectResult(res);
}

/*[clinic input]
array.array.tofile

    cls: defining_class
    f: object
    /

Write all items (as machine values) to the file object f.
[clinic start generated code]*/

static PyValue
array_array_tofile_impl(arrayobject *self, PyTypeObject *cls,
                        PyValueBorrow f)
/*[clinic end generated code: output=ed08c83a46fe3a20 input=5a24da7a7b407b52]*/
{
    Py_ssize_t nbytes = Py_SIZE(self) * self->ob_descr->itemsize;
    /* Write 64K blocks at a time */
    /* XXX Make the block size settable */
    int BLOCKSIZE = 64*1024;
    Py_ssize_t nblocks = (nbytes + BLOCKSIZE - 1) / BLOCKSIZE;
    Py_ssize_t i;

    if (Py_SIZE(self) == 0)
        goto done;


    array_state *state = get_array_state_by_class(cls);
    assert(state != NULL);

    for (i = 0; i < nblocks; i++) {
        char* ptr = self->ob_item + i*BLOCKSIZE;
        Py_ssize_t size = BLOCKSIZE;
        PyObject *bytes, *res;

        if (i*BLOCKSIZE + size > nbytes)
            size = nbytes - i*BLOCKSIZE;
        bytes = PyBytes_FromStringAndSize(ptr, size);
        if (bytes == NULL)
            return PyValue_NULL;
        PyObject *fo = _PyValue_AsObjectAt(f, BOX_SITE_PARSER);
        if (fo == NULL) {
            Py_DECREF(bytes);
            return PyValue_NULL;
        }
        res = PyObject_CallMethodOneArg(fo, state->str_write, bytes);
        Py_DECREF(fo);
        Py_DECREF(bytes);
        if (res == NULL)
            return PyValue_NULL;
        Py_DECREF(res); /* drop write result */
    }

  done:
    return PyValue_None;
}

/*[clinic input]
array.array.fromlist

    list: object
    /

Append items to array from list.
[clinic start generated code]*/

static PyValue
array_array_fromlist_impl(arrayobject *self, PyValueBorrow list)
/*[clinic end generated code: output=76b9a007b148eb7f input=be2605a96c49680f]*/
{
    Py_ssize_t n;

    if (!(PyValue_IsObject(list) && PyList_Check(PyValue_AsKnownObjectBorrow(list)))) {
        PyErr_SetString(PyExc_TypeError, "arg must be list");
        return PyValue_NULL;
    }
    PyObject *lst = PyValue_AsKnownObjectBorrow(list);  // checked above
    n = PyList_Size(lst);
    if (n > 0) {
        Py_ssize_t i, old_size;
        old_size = Py_SIZE(self);
        if (array_resize(self, old_size + n) == -1)
            return PyValue_NULL;
        for (i = 0; i < n; i++) {
            PyValue item = PyList_GetValue(lst, i);
            if (PyValue_IsNull(item)) {
                array_resize(self, old_size);
                return PyValue_NULL;
            }
            int res = (*self->ob_descr->setitem)(self,
                            Py_SIZE(self) - n + i, PyValue_Borrow(item));
            PyValue_CLOSE(item);
            if (res != 0) {
                array_resize(self, old_size);
                return PyValue_NULL;
            }
            if (n != PyList_GET_SIZE(lst)) {
                PyErr_SetString(PyExc_RuntimeError,
                                "list changed size during iteration");
                array_resize(self, old_size);
                return PyValue_NULL;
            }
        }
    }
    return PyValue_None;
}

/*[clinic input]
array.array.tolist

Convert array to an ordinary list with the same items.
[clinic start generated code]*/

static PyValue
array_array_tolist_impl(arrayobject *self)
/*[clinic end generated code: output=56f5bedd3896d055 input=a8d7784a94f86b53]*/
{
    PyObject *list = PyList_New(Py_SIZE(self));
    Py_ssize_t i;

    if (list == NULL)
        return PyValue_NULL;
    for (i = 0; i < Py_SIZE(self); i++) {
        PyValue v = getarrayitem((PyObject *)self, i);
        if (PyValue_IsNull(v))
            goto error;
        PyList_SET_VALUE(list, i, v);
    }
    return _PyValue_FromObjectResult(list);

error:
    Py_DECREF(list);
    return PyValue_NULL;
}

static PyObject *
frombytes(arrayobject *self, Py_buffer *buffer)
{
    int itemsize = self->ob_descr->itemsize;
    Py_ssize_t n;
    if (buffer->itemsize != 1) {
        PyBuffer_Release(buffer);
        PyErr_SetString(PyExc_TypeError, "a bytes-like object is required");
        return NULL;
    }
    n = buffer->len;
    if (n % itemsize != 0) {
        PyBuffer_Release(buffer);
        PyErr_SetString(PyExc_ValueError,
                   "bytes length not a multiple of item size");
        return NULL;
    }
    n = n / itemsize;
    if (n > 0) {
        Py_ssize_t old_size = Py_SIZE(self);
        if ((n > PY_SSIZE_T_MAX - old_size) ||
            ((old_size + n) > PY_SSIZE_T_MAX / itemsize)) {
                PyBuffer_Release(buffer);
                return PyErr_NoMemory();
        }
        if (array_resize(self, old_size + n) == -1) {
            PyBuffer_Release(buffer);
            return NULL;
        }
        memcpy(self->ob_item + old_size * itemsize,
            buffer->buf, n * itemsize);
    }
    PyBuffer_Release(buffer);
    Py_RETURN_NONE;
}

/*[clinic input]
@permit_long_summary
array.array.frombytes

    buffer: Py_buffer
    /

Appends items from the string, interpreting it as an array of machine values, as if it had been read from a file using the fromfile() method.
[clinic start generated code]*/

static PyValue
array_array_frombytes_impl(arrayobject *self, Py_buffer *buffer)
/*[clinic end generated code: output=383b1146c7bdfa03 input=6b90ce5895f677a4]*/
{
    return _PyValue_FromObjectResult(frombytes(self, buffer));
}

/*[clinic input]
@permit_long_summary
array.array.tobytes

Convert the array to an array of machine values and return the bytes representation.
[clinic start generated code]*/

static PyValue
array_array_tobytes_impl(arrayobject *self)
/*[clinic end generated code: output=0cc41b0f06c42829 input=41081256b97f9d7a]*/
{
    if (Py_SIZE(self) <= PY_SSIZE_T_MAX / self->ob_descr->itemsize) {
        return _PyValue_FromObjectResult(PyBytes_FromStringAndSize(self->ob_item,
                            Py_SIZE(self) * self->ob_descr->itemsize));
    } else {
        return _PyValue_FromObjectResult(PyErr_NoMemory());
    }
}

/*[clinic input]
array.array.fromunicode

    ustr: unicode
    /

Extends this array with data from the unicode string ustr.

The array must be a unicode type array; otherwise a ValueError is
raised.  Use array.frombytes(ustr.encode(...)) to append Unicode
data to an array of some other type.
[clinic start generated code]*/

static PyValue
array_array_fromunicode_impl(arrayobject *self, PyObject *ustr)
/*[clinic end generated code: output=194da2ca280d9dea input=01fa592ec7b948b6]*/
{
    const char *typecode = self->ob_descr->typecode;
    if (strcmp(typecode, "w") != 0) {
        PyErr_SetString(PyExc_ValueError,
            "fromunicode() may only be called on "
            "unicode type ('w') arrays");
        return PyValue_NULL;
    }

    Py_ssize_t ustr_length = PyUnicode_GetLength(ustr);
    Py_ssize_t old_size = Py_SIZE(self);
    Py_ssize_t new_size = old_size + ustr_length;

    if (new_size < 0 || (size_t)new_size > PY_SSIZE_T_MAX / sizeof(Py_UCS4)) {
        return _PyValue_FromObjectResult(PyErr_NoMemory());
    }
    if (array_resize(self, new_size) == -1) {
        return PyValue_NULL;
    }

    // must not fail
    Py_UCS4 *u = PyUnicode_AsUCS4(ustr, ((Py_UCS4*)self->ob_item) + old_size,
                                  ustr_length, 0);
    assert(u != NULL);
    (void)u; // Suppress unused_variable warning.

    return PyValue_None;
}

/*[clinic input]
array.array.tounicode

Extends this array with data from the unicode string ustr.

Convert the array to a unicode string.  The array must be a unicode
type array; otherwise a ValueError is raised.  Use
array.tobytes().decode() to obtain a unicode string from an array of
some other type.
[clinic start generated code]*/

static PyValue
array_array_tounicode_impl(arrayobject *self)
/*[clinic end generated code: output=3586923be3b9b3d4 input=d4d5f398aa71a2be]*/
{
    const char *typecode = self->ob_descr->typecode;
    if (strcmp(typecode, "w") != 0) {
        PyErr_SetString(PyExc_ValueError,
             "tounicode() may only be called on unicode type ('w') arrays");
        return PyValue_NULL;
    }
    int byteorder = 0; // native byteorder
    return _PyValue_FromObjectResult(PyUnicode_DecodeUTF32((const char *) self->ob_item, Py_SIZE(self) * 4,
                                 NULL, &byteorder));
}

/*[clinic input]
array.array.__sizeof__

Size of the array in memory, in bytes.
[clinic start generated code]*/

static PyValue
array_array___sizeof___impl(arrayobject *self)
/*[clinic end generated code: output=8212ef4db49f657f input=805586565bf2b3c6]*/
{
    size_t res = _PyObject_SIZE(Py_TYPE(self));
    res += (size_t)self->allocated * (size_t)self->ob_descr->itemsize;
    return PyValue_FromUInt64(res);
}


/*********************** Pickling support ************************/

static const struct mformatdescr {
    size_t size;
    int is_signed;
    int is_big_endian;
} mformat_descriptors[] = {
    {1, 0, 0},                  /* 0: UNSIGNED_INT8 */
    {1, 1, 0},                  /* 1: SIGNED_INT8 */
    {2, 0, 0},                  /* 2: UNSIGNED_INT16_LE */
    {2, 0, 1},                  /* 3: UNSIGNED_INT16_BE */
    {2, 1, 0},                  /* 4: SIGNED_INT16_LE */
    {2, 1, 1},                  /* 5: SIGNED_INT16_BE */
    {4, 0, 0},                  /* 6: UNSIGNED_INT32_LE */
    {4, 0, 1},                  /* 7: UNSIGNED_INT32_BE */
    {4, 1, 0},                  /* 8: SIGNED_INT32_LE */
    {4, 1, 1},                  /* 9: SIGNED_INT32_BE */
    {8, 0, 0},                  /* 10: UNSIGNED_INT64_LE */
    {8, 0, 1},                  /* 11: UNSIGNED_INT64_BE */
    {8, 1, 0},                  /* 12: SIGNED_INT64_LE */
    {8, 1, 1},                  /* 13: SIGNED_INT64_BE */
    {4, 0, 0},                  /* 14: IEEE_754_FLOAT_LE */
    {4, 0, 1},                  /* 15: IEEE_754_FLOAT_BE */
    {8, 0, 0},                  /* 16: IEEE_754_DOUBLE_LE */
    {8, 0, 1},                  /* 17: IEEE_754_DOUBLE_BE */
    {4, 0, 0},                  /* 18: UTF16_LE */
    {4, 0, 1},                  /* 19: UTF16_BE */
    {8, 0, 0},                  /* 20: UTF32_LE */
    {8, 0, 1},                  /* 21: UTF32_BE */
    {8, 0, 0},                  /* 22: IEEE_754_FLOAT_COMPLEX_LE */
    {8, 0, 1},                  /* 23: IEEE_754_FLOAT_COMPLEX_BE */
    {16, 0, 0},                 /* 24: IEEE_754_DOUBLE_COMPLEX_LE */
    {16, 0, 1},                 /* 25: IEEE_754_DOUBLE_COMPLEX_BE */
    {2, 0, 0},                  /* 26: IEEE_754_FLOAT16_LE */
    {2, 0, 1}                   /* 27: IEEE_754_FLOAT16_BE */
};


/*
 * Internal: This function is used to find the machine format of a given
 * array type code. This returns UNKNOWN_FORMAT when the machine format cannot
 * be found.
 */
static enum machine_format_code
typecode_to_mformat_code(const char *typecode)
{
    const int is_big_endian = PY_BIG_ENDIAN;

    size_t intsize;
    int is_signed;

    switch (typecode[0]) {
    case 'b':
        return SIGNED_INT8;
    case 'B':
        return UNSIGNED_INT8;

    case 'w':
        return UTF32_LE + is_big_endian;

    case 'e':
        return _PY_FLOAT_BIG_ENDIAN ? IEEE_754_FLOAT16_BE : IEEE_754_FLOAT16_LE;

    case 'f':
        return _PY_FLOAT_BIG_ENDIAN ? IEEE_754_FLOAT_BE : IEEE_754_FLOAT_LE;

    case 'd':
        return _PY_FLOAT_BIG_ENDIAN ? IEEE_754_DOUBLE_BE : IEEE_754_DOUBLE_LE;

    case 'Z': {
        switch (typecode[1]) {
        case 'f':
            return _PY_FLOAT_BIG_ENDIAN ? \
                IEEE_754_FLOAT_COMPLEX_BE : IEEE_754_FLOAT_COMPLEX_LE;

        case 'd':
            return _PY_FLOAT_BIG_ENDIAN ? \
                IEEE_754_DOUBLE_COMPLEX_BE : IEEE_754_DOUBLE_COMPLEX_LE;

        default:
            return UNKNOWN_FORMAT;
        }
    }

    /* Integers */
    case 'h':
        intsize = sizeof(short);
        is_signed = 1;
        break;
    case 'H':
        intsize = sizeof(short);
        is_signed = 0;
        break;
    case 'i':
        intsize = sizeof(int);
        is_signed = 1;
        break;
    case 'I':
        intsize = sizeof(int);
        is_signed = 0;
        break;
    case 'l':
        intsize = sizeof(long);
        is_signed = 1;
        break;
    case 'L':
        intsize = sizeof(long);
        is_signed = 0;
        break;
    case 'q':
        intsize = sizeof(long long);
        is_signed = 1;
        break;
    case 'Q':
        intsize = sizeof(long long);
        is_signed = 0;
        break;
    default:
        return UNKNOWN_FORMAT;
    }
    switch (intsize) {
    case 2:
        return UNSIGNED_INT16_LE + is_big_endian + (2 * is_signed);
    case 4:
        return UNSIGNED_INT32_LE + is_big_endian + (2 * is_signed);
    case 8:
        return UNSIGNED_INT64_LE + is_big_endian + (2 * is_signed);
    default:
        return UNKNOWN_FORMAT;
    }
}

/* Forward declaration. */
static PyObject *array_new(PyTypeObject *type, PyObject *args, PyObject *kwds);

/*
 * Internal: This function wraps the array constructor--i.e., array_new()--to
 * allow the creation of array objects from C code without having to deal
 * directly the tuple argument of array_new(). The typecode argument is a
 * string, like "i" or "f" for example, representing an array
 * type code. The items argument is a bytes or a list object from which
 * contains the initial value of the array.
 *
 * On success, this functions returns the array object created. Otherwise,
 * NULL is returned to indicate a failure.
 */
static PyObject *
make_array(PyTypeObject *arraytype, const char *typecode, PyObject *items)
{
    PyObject *new_args;
    PyObject *array_obj;
    PyObject *typecode_obj;

    assert(arraytype != NULL);
    assert(items != NULL);

    typecode_obj = PyUnicode_FromString(typecode);
    if (typecode_obj == NULL)
        return NULL;

    new_args = _PyTuple_FromPairTakeValue(PyValue_PrepareOwned(typecode_obj), PyValue_DUP(PyValue_FromObjectBorrow(items)));
    if (new_args == NULL) {
        return NULL;
    }

    array_obj = array_new(arraytype, new_args, NULL);
    Py_DECREF(new_args);
    if (array_obj == NULL)
        return NULL;

    return array_obj;
}

/*
 * This functions is a special constructor used when unpickling an array. It
 * provides a portable way to rebuild an array from its memory representation.
 */
/*[clinic input]
array._array_reconstructor

    arraytype: object
    typecode: str
    mformat_code: int(type="enum machine_format_code")
    items: object
    /

Internal. Used for pickling support.
[clinic start generated code]*/

static PyValue
array__array_reconstructor_impl(PyObject *module, PyValueBorrow arraytype,
                                const char *typecode,
                                enum machine_format_code mformat_code,
                                PyValueBorrow items)
/*[clinic end generated code: output=fb00128e97f15ca2 input=e320eceff14356bf]*/
{
    array_state *state = get_array_state(module);
    PyObject *converted_items;
    PyObject *result;
    const struct arraydescr *descr;

    if (!PyValue_IsObject(arraytype) ||
        !PyType_Check(PyValue_AsKnownObjectBorrow(arraytype)))
    {
        PyErr_Format(PyExc_TypeError,
            "first argument must be a type object, not %.200s",
            PyValue_TYPE(arraytype)->tp_name);
        return PyValue_NULL;
    }
    PyTypeObject *arraytype_obj =
        (PyTypeObject *)PyValue_AsKnownObjectBorrow(arraytype);
    if (!PyType_IsSubtype(arraytype_obj, state->ArrayType)) {
        PyErr_Format(PyExc_TypeError,
            "%.200s is not a subtype of %.200s",
            arraytype_obj->tp_name, state->ArrayType->tp_name);
        return PyValue_NULL;
    }
    for (descr = descriptors; descr->typecode[0] != 0; descr++) {
        if (strcmp(descr->typecode, typecode) == 0) {
            break;
        }
    }
    if (descr->typecode[0] == 0) {
        PyErr_SetString(PyExc_ValueError,
                        "second argument must be a valid type code");
        return PyValue_NULL;
    }
    if (mformat_code < MACHINE_FORMAT_CODE_MIN ||
        mformat_code > MACHINE_FORMAT_CODE_MAX) {
        PyErr_SetString(PyExc_ValueError,
            "third argument must be a valid machine format code.");
        return PyValue_NULL;
    }
    if (!(PyValue_IsObject(items) && PyBytes_Check(PyValue_AsKnownObjectBorrow(items)))) {
        PyErr_Format(PyExc_TypeError,
            "fourth argument should be bytes, not %.200s",
            PyValue_TYPE(items)->tp_name);
        return PyValue_NULL;
    }

    PyObject *itemso = PyValue_AsKnownObjectBorrow(items);  // bytes, checked above

    /* Fast path: No decoding has to be done. */
    if (mformat_code == typecode_to_mformat_code(typecode) ||
        mformat_code == UNKNOWN_FORMAT) {
        return _PyValue_FromObjectResult(make_array(arraytype_obj, typecode, itemso));
    }

    /* Slow path: Decode the byte string according to the given machine
     * format code. This occurs when the computer unpickling the array
     * object is architecturally different from the one that pickled the
     * array.
     */
    if (Py_SIZE(itemso) % mformat_descriptors[mformat_code].size != 0) {
        PyErr_SetString(PyExc_ValueError,
                        "string length not a multiple of item size");
        return PyValue_NULL;
    }
    switch (mformat_code) {
    case IEEE_754_FLOAT16_LE:
    case IEEE_754_FLOAT16_BE: {
        Py_ssize_t i;
        int le = (mformat_code == IEEE_754_FLOAT16_LE) ? 1 : 0;
        Py_ssize_t itemcount = Py_SIZE(itemso) / 2;
        const char *memstr = PyBytes_AS_STRING(itemso);

        converted_items = PyList_New(itemcount);
        if (converted_items == NULL)
            return PyValue_NULL;
        for (i = 0; i < itemcount; i++) {
            PyObject *pyfloat = PyFloat_FromDouble(
                PyFloat_Unpack2(&memstr[i * 2], le));
            if (pyfloat == NULL) {
                Py_DECREF(converted_items);
                return PyValue_NULL;
            }
            PyList_SET_VALUE(converted_items, i, PyValue_PrepareOwned(pyfloat));
        }
        break;
    }
    case IEEE_754_FLOAT_LE:
    case IEEE_754_FLOAT_BE: {
        Py_ssize_t i;
        int le = (mformat_code == IEEE_754_FLOAT_LE) ? 1 : 0;
        Py_ssize_t itemcount = Py_SIZE(itemso) / 4;
        const char *memstr = PyBytes_AS_STRING(itemso);

        converted_items = PyList_New(itemcount);
        if (converted_items == NULL)
            return PyValue_NULL;
        for (i = 0; i < itemcount; i++) {
            PyObject *pyfloat = PyFloat_FromDouble(
                PyFloat_Unpack4(&memstr[i * 4], le));
            if (pyfloat == NULL) {
                Py_DECREF(converted_items);
                return PyValue_NULL;
            }
            PyList_SET_VALUE(converted_items, i, PyValue_PrepareOwned(pyfloat));
        }
        break;
    }
    case IEEE_754_DOUBLE_LE:
    case IEEE_754_DOUBLE_BE: {
        Py_ssize_t i;
        int le = (mformat_code == IEEE_754_DOUBLE_LE) ? 1 : 0;
        Py_ssize_t itemcount = Py_SIZE(itemso) / 8;
        const char *memstr = PyBytes_AS_STRING(itemso);

        converted_items = PyList_New(itemcount);
        if (converted_items == NULL)
            return PyValue_NULL;
        for (i = 0; i < itemcount; i++) {
            PyObject *pyfloat = PyFloat_FromDouble(
                PyFloat_Unpack8(&memstr[i * 8], le));
            if (pyfloat == NULL) {
                Py_DECREF(converted_items);
                return PyValue_NULL;
            }
            PyList_SET_VALUE(converted_items, i, PyValue_PrepareOwned(pyfloat));
        }
        break;
    }
    case IEEE_754_FLOAT_COMPLEX_LE:
    case IEEE_754_FLOAT_COMPLEX_BE: {
        Py_ssize_t i;
        int le = (mformat_code == IEEE_754_FLOAT_COMPLEX_LE) ? 1 : 0;
        Py_ssize_t itemcount = Py_SIZE(itemso) / 8;
        const char *memstr = PyBytes_AS_STRING(itemso);

        converted_items = PyList_New(itemcount);
        if (converted_items == NULL) {
            return PyValue_NULL;
        }
        for (i = 0; i < itemcount; i++) {
            PyObject *pycomplex = PyComplex_FromDoubles(
                PyFloat_Unpack4(&memstr[i * 8], le),
                PyFloat_Unpack4(&memstr[i * 8] + 4, le));
            if (pycomplex == NULL) {
                Py_DECREF(converted_items);
                return PyValue_NULL;
            }
            PyList_SET_VALUE(converted_items, i, PyValue_PrepareOwned(pycomplex));
        }
        break;
    }
    case IEEE_754_DOUBLE_COMPLEX_LE:
    case IEEE_754_DOUBLE_COMPLEX_BE: {
        Py_ssize_t i;
        int le = (mformat_code == IEEE_754_DOUBLE_COMPLEX_LE) ? 1 : 0;
        Py_ssize_t itemcount = Py_SIZE(itemso) / 16;
        const char *memstr = PyBytes_AS_STRING(itemso);

        converted_items = PyList_New(itemcount);
        if (converted_items == NULL) {
            return PyValue_NULL;
        }
        for (i = 0; i < itemcount; i++) {
            PyObject *pycomplex = PyComplex_FromDoubles(
                PyFloat_Unpack8(&memstr[i * 16], le),
                PyFloat_Unpack8(&memstr[i * 16] + 8, le));
            if (pycomplex == NULL) {
                Py_DECREF(converted_items);
                return PyValue_NULL;
            }
            PyList_SET_VALUE(converted_items, i, PyValue_PrepareOwned(pycomplex));
        }
        break;
    }
    case UTF16_LE:
    case UTF16_BE: {
        int byteorder = (mformat_code == UTF16_LE) ? -1 : 1;
        converted_items = PyUnicode_DecodeUTF16(
            PyBytes_AS_STRING(itemso), Py_SIZE(itemso),
            "strict", &byteorder);
        if (converted_items == NULL)
            return PyValue_NULL;
        break;
    }
    case UTF32_LE:
    case UTF32_BE: {
        int byteorder = (mformat_code == UTF32_LE) ? -1 : 1;
        converted_items = PyUnicode_DecodeUTF32(
            PyBytes_AS_STRING(itemso), Py_SIZE(itemso),
            "strict", &byteorder);
        if (converted_items == NULL)
            return PyValue_NULL;
        break;
    }

    case UNSIGNED_INT8:
    case SIGNED_INT8:
    case UNSIGNED_INT16_LE:
    case UNSIGNED_INT16_BE:
    case SIGNED_INT16_LE:
    case SIGNED_INT16_BE:
    case UNSIGNED_INT32_LE:
    case UNSIGNED_INT32_BE:
    case SIGNED_INT32_LE:
    case SIGNED_INT32_BE:
    case UNSIGNED_INT64_LE:
    case UNSIGNED_INT64_BE:
    case SIGNED_INT64_LE:
    case SIGNED_INT64_BE: {
        Py_ssize_t i;
        const struct mformatdescr mf_descr =
            mformat_descriptors[mformat_code];
        Py_ssize_t itemcount = Py_SIZE(itemso) / mf_descr.size;
        const unsigned char *memstr =
            (unsigned char *)PyBytes_AS_STRING(itemso);
        const struct arraydescr *descr;

        /* If possible, try to pack array's items using a data type
         * that fits better. This may result in an array with narrower
         * or wider elements.
         *
         * For example, if a 32-bit machine pickles an L-code array of
         * unsigned longs, then the array will be unpickled by 64-bit
         * machine as an I-code array of unsigned ints.
         *
         * XXX: Is it possible to write a unit test for this?
         */
        for (descr = descriptors; descr->typecode[0] != 0; descr++) {
            if (descr->is_integer_type &&
                (size_t)descr->itemsize == mf_descr.size &&
                descr->is_signed == mf_descr.is_signed)
            {
                typecode = descr->typecode;
            }
        }

        converted_items = PyList_New(itemcount);
        if (converted_items == NULL)
            return PyValue_NULL;
        for (i = 0; i < itemcount; i++) {
            PyObject *pylong;

            pylong = _PyLong_FromByteArray(
                &memstr[i * mf_descr.size],
                mf_descr.size,
                !mf_descr.is_big_endian,
                mf_descr.is_signed);
            if (pylong == NULL) {
                Py_DECREF(converted_items);
                return PyValue_NULL;
            }
            PyList_SET_VALUE(converted_items, i, PyValue_PrepareOwned(pylong));
        }
        break;
    }
    case UNKNOWN_FORMAT:
        /* Impossible, but needed to shut up GCC about the unhandled
         * enumeration value.
         */
    default:
        PyErr_BadArgument();
        return PyValue_NULL;
    }

    result = make_array(arraytype_obj, typecode, converted_items);
    Py_DECREF(converted_items);
    return _PyValue_FromObjectResult(result);
}

/*[clinic input]
array.array.__reduce_ex__

    cls: defining_class
    value: object
    /

Return state information for pickling.
[clinic start generated code]*/

static PyValue
array_array___reduce_ex___impl(arrayobject *self, PyTypeObject *cls,
                               PyValueBorrow value)
/*[clinic end generated code: output=a301e64545780db8 input=19968cf0f91d3eea]*/
{
    PyObject *dict;
    PyObject *result;
    PyObject *array_str;
    const char *typecode = self->ob_descr->typecode;
    int mformat_code;
    long protocol;

    array_state *state = get_array_state_by_class(cls);
    assert(state != NULL);

    if (state->array_reconstructor == NULL) {
        state->array_reconstructor = PyImport_ImportModuleAttrString(
                "array", "_array_reconstructor");
        if (state->array_reconstructor == NULL) {
            return PyValue_NULL;
        }
    }

    if (!PyType_IsSubtype(PyValue_TYPE(value), &PyLong_Type)) {
        PyErr_SetString(PyExc_TypeError,
                        "__reduce_ex__ argument should be an integer");
        return PyValue_NULL;
    }
    protocol = _PyValue_AsLong(value);
    if (protocol == -1 && PyErr_Occurred())
        return PyValue_NULL;

    if (PyObject_GetOptionalAttr((PyObject *)self, state->str___dict__, &dict) < 0) {
        return PyValue_NULL;
    }
    if (dict == NULL) {
        dict = Py_NewRef(Py_None);
    }

    mformat_code = typecode_to_mformat_code(typecode);
    if (mformat_code == UNKNOWN_FORMAT || protocol < 3) {
        /* Convert the array to a list if we got something weird
         * (e.g., non-IEEE floats), or we are pickling the array using
         * a Python 2.x compatible protocol.
         *
         * It is necessary to use a list representation for Python 2.x
         * compatible pickle protocol, since Python 2's str objects
         * are unpickled as unicode by Python 3. Thus it is impossible
         * to make arrays unpicklable by Python 3 by using their memory
         * representation, unless we resort to ugly hacks such as
         * coercing unicode objects to bytes in array_reconstructor.
         */
        PyObject *list;
        list = _PyValue_AsObjectResultAt(array_array_tolist_impl(self),
                                         BOX_SITE_PARSER);
        if (list == NULL) {
            Py_DECREF(dict);
            return PyValue_NULL;
        }
        result = Py_BuildValue(
            "O(sO)O", Py_TYPE(self), typecode, list, dict);
        Py_DECREF(list);
        Py_DECREF(dict);
        return _PyValue_FromObjectResult(result);
    }

    array_str = _PyValue_AsObjectResultAt(array_array_tobytes_impl(self),
                                          BOX_SITE_PARSER);
    if (array_str == NULL) {
        Py_DECREF(dict);
        return PyValue_NULL;
    }

    assert(state->array_reconstructor != NULL);
    result = Py_BuildValue(
        "O(OsiN)O", state->array_reconstructor, Py_TYPE(self), typecode,
        mformat_code, array_str, dict);
    Py_DECREF(dict);
    return _PyValue_FromObjectResult(result);
}

static PyObject *
array_get_typecode(PyObject *op, void *Py_UNUSED(closure))
{
    arrayobject *a = arrayobject_CAST(op);
    const char *typecode = a->ob_descr->typecode;
    return PyUnicode_FromString(typecode);
}

static PyObject *
array_get_itemsize(PyObject *op, void *Py_UNUSED(closure))
{
    arrayobject *a = arrayobject_CAST(op);
    return PyLong_FromLong((long)a->ob_descr->itemsize);
}

static PyGetSetDef array_getsets [] = {
    {"typecode", array_get_typecode, NULL,
     "the typecode character used to create the array"},
    {"itemsize", array_get_itemsize, NULL,
     "the size, in bytes, of one array item"},
    {NULL}
};

static PyMethodDef array_methods[] = {
    ARRAY_ARRAY_APPEND_METHODDEF
    ARRAY_ARRAY_BUFFER_INFO_METHODDEF
    ARRAY_ARRAY_BYTESWAP_METHODDEF
    ARRAY_ARRAY_CLEAR_METHODDEF
    ARRAY_ARRAY___COPY___METHODDEF
    ARRAY_ARRAY_COUNT_METHODDEF
    ARRAY_ARRAY___DEEPCOPY___METHODDEF
    ARRAY_ARRAY_EXTEND_METHODDEF
    ARRAY_ARRAY_FROMFILE_METHODDEF
    ARRAY_ARRAY_FROMLIST_METHODDEF
    ARRAY_ARRAY_FROMBYTES_METHODDEF
    ARRAY_ARRAY_FROMUNICODE_METHODDEF
    ARRAY_ARRAY_INDEX_METHODDEF
    ARRAY_ARRAY_INSERT_METHODDEF
    ARRAY_ARRAY_POP_METHODDEF
    ARRAY_ARRAY___REDUCE_EX___METHODDEF
    ARRAY_ARRAY_REMOVE_METHODDEF
    ARRAY_ARRAY_REVERSE_METHODDEF
    ARRAY_ARRAY_TOFILE_METHODDEF
    ARRAY_ARRAY_TOLIST_METHODDEF
    ARRAY_ARRAY_TOBYTES_METHODDEF
    ARRAY_ARRAY_TOUNICODE_METHODDEF
    ARRAY_ARRAY___SIZEOF___METHODDEF
    {"__class_getitem__", Py_GenericAlias, METH_O|METH_CLASS,
     PyDoc_STR("Arrays are generic over the type of their elements")},
    {NULL, NULL}  /* sentinel */
};

static PyObject *
array_repr(PyObject *op)
{
    const char *typecode;
    PyObject *s, *v = NULL;
    Py_ssize_t len;
    arrayobject *a = arrayobject_CAST(op);

    len = Py_SIZE(a);
    typecode = a->ob_descr->typecode;
    if (len == 0) {
        return PyUnicode_FromFormat("%s('%s')",
                                    _PyType_Name(Py_TYPE(a)), typecode);
    }
    if (strcmp(typecode, "w") == 0) {
        v = _PyValue_AsObjectResultAt(array_array_tounicode_impl(a),
                                      BOX_SITE_PARSER);
    } else {
        v = _PyValue_AsObjectResultAt(array_array_tolist_impl(a),
                                      BOX_SITE_PARSER);
    }
    if (v == NULL)
        return NULL;

    s = PyUnicode_FromFormat("%s('%s', %R)",
                             _PyType_Name(Py_TYPE(a)), typecode, v);
    Py_DECREF(v);
    return s;
}

/* The index of an int, or of what __index__ gives. Returns false if item is
   no index (the caller tries a slice next). */
static bool
array_index_of(PyValueBorrow item, Py_ssize_t *i)
{
    if (PyValue_IsInlineInt(item)) {
        *i = PyValue_InlineInt64(item);
        return true;
    }
    if (!PyValue_IsObject(item) ||
        !PyIndex_Check(PyValue_AsKnownObjectBorrow(item))) {
        return false;
    }
    *i = _PyValue_AsSsize_t(item, PyExc_IndexError);
    return true;
}

static PyValue
array_subscr_value(PyObject *op, PyValueBorrow key)
{
    arrayobject *self = arrayobject_CAST(op);
    array_state *state = find_array_state_by_type(Py_TYPE(self));
    Py_ssize_t i;

    if (array_index_of(key, &i)) {
        if (i==-1 && PyErr_Occurred()) {
            return PyValue_NULL;
        }
        if (i < 0)
            i += Py_SIZE(self);
        return array_item_value(op, i);
    }
    PyObject *item = PyValue_IsObject(key) ? PyValue_AsKnownObjectBorrow(key) : NULL;
    if (item != NULL && PySlice_Check(item)) {
        Py_ssize_t start, stop, step, slicelength;
        size_t cur;
        PyObject* result;
        arrayobject* ar;
        int itemsize = self->ob_descr->itemsize;

        if (PySlice_Unpack(item, &start, &stop, &step) < 0) {
            return PyValue_NULL;
        }
        slicelength = PySlice_AdjustIndices(Py_SIZE(self), &start, &stop,
                                            step);

        if (slicelength <= 0) {
            return _PyValue_FromObjectResult(
                newarrayobject(state->ArrayType, 0, self->ob_descr));
        }
        else if (step == 1) {
            PyObject *result = newarrayobject_untracked(state->ArrayType, slicelength, self->ob_descr);
            if (result == NULL)
                return PyValue_NULL;
            memcpy(((arrayobject *)result)->ob_item,
                   self->ob_item + start * itemsize,
                   slicelength * itemsize);
            _PyObject_GC_TRACK(result);
            return _PyValue_FromObjectResult(result);
        }
        else {
            result = newarrayobject_untracked(state->ArrayType, slicelength, self->ob_descr);
            if (!result) return PyValue_NULL;

            ar = (arrayobject*)result;

            for (cur = start, i = 0; i < slicelength;
                 cur += step, i++) {
                memcpy(ar->ob_item + i*itemsize,
                       self->ob_item + cur*itemsize,
                       itemsize);
            }

            _PyObject_GC_TRACK(result);
            return _PyValue_FromObjectResult(result);
        }
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "array indices must be integers");
        return PyValue_NULL;
    }
}

_Py_VALUE_THUNK_SUBSCRIPT(array_subscr, array_subscr_value)

static int
array_ass_subscr_value(PyObject *op, PyValueBorrow key, PyValueBorrow value_v)
{
    Py_ssize_t start, stop, step, slicelength, needed;
    arrayobject *self = arrayobject_CAST(op);
    array_state* state = find_array_state_by_type(Py_TYPE(self));
    arrayobject* other;
    int itemsize;
    Py_ssize_t i;
    PyObject *item = PyValue_IsObject(key) ? PyValue_AsKnownObjectBorrow(key) : NULL;
    PyObject *value = PyValue_IsObject(value_v) ? PyValue_AsKnownObjectBorrow(value_v) : NULL;

    if (array_index_of(key, &i)) {
        if (i == -1 && PyErr_Occurred())
            return -1;
        if (i < 0)
            i += Py_SIZE(self);
        if (i < 0 || i >= Py_SIZE(self)) {
            PyErr_SetString(PyExc_IndexError,
                "array assignment index out of range");
            return -1;
        }
        if (PyValue_IsNull(value_v)) {
            /* Fall through to slice assignment */
            start = i;
            stop = i + 1;
            step = 1;
            slicelength = 1;
        }
        else
            return (*self->ob_descr->setitem)(self, i, value_v);
    }
    else if (item != NULL && PySlice_Check(item)) {
        if (PySlice_Unpack(item, &start, &stop, &step) < 0) {
            return -1;
        }
        slicelength = PySlice_AdjustIndices(Py_SIZE(self), &start, &stop,
                                            step);
    }
    else {
        PyErr_SetString(PyExc_TypeError,
                        "array indices must be integers");
        return -1;
    }
    if (PyValue_IsNull(value_v)) {
        other = NULL;
        needed = 0;
    }
    else if (value != NULL && array_Check(value, state)) {
        other = (arrayobject *)value;
        needed = Py_SIZE(other);
        if (self == other) {
            /* Special case "self[i:j] = self" -- copy self first */
            int ret;
            value = array_slice(other, 0, needed);
            if (value == NULL)
                return -1;
            ret = array_ass_subscr_value(op, key,
                                         PyValue_FromObjectBorrow(value));
            Py_DECREF(value);
            return ret;
        }
        if (other->ob_descr != self->ob_descr) {
            PyErr_BadArgument();
            return -1;
        }
    }
    else {
        PyErr_Format(PyExc_TypeError,
         "can only assign array (not \"%.200s\") to array slice",
                     value != NULL ? Py_TYPE(value)->tp_name
                     : PyValue_IsInlineInt(value_v) ? "int" : "float");
        return -1;
    }
    itemsize = self->ob_descr->itemsize;
    /* for 'a[2:1] = ...', the insertion point is 'start', not 'stop' */
    if ((step > 0 && stop < start) ||
        (step < 0 && stop > start))
        stop = start;

    /* Issue #4509: If the array has exported buffers and the slice
       assignment would change the size of the array, fail early to make
       sure we don't modify it. */
    if ((needed == 0 || slicelength != needed) && self->ob_exports > 0) {
        PyErr_SetString(PyExc_BufferError,
            "cannot resize an array that is exporting buffers");
        return -1;
    }

    if (step == 1) {
        if (slicelength > needed) {
            memmove(self->ob_item + (start + needed) * itemsize,
                self->ob_item + stop * itemsize,
                (Py_SIZE(self) - stop) * itemsize);
            if (array_resize(self, Py_SIZE(self) +
                needed - slicelength) < 0)
                return -1;
        }
        else if (slicelength < needed) {
            if (array_resize(self, Py_SIZE(self) +
                needed - slicelength) < 0)
                return -1;
            memmove(self->ob_item + (start + needed) * itemsize,
                self->ob_item + stop * itemsize,
                (Py_SIZE(self) - start - needed) * itemsize);
        }
        if (needed > 0)
            memcpy(self->ob_item + start * itemsize,
                   other->ob_item, needed * itemsize);
        return 0;
    }
    else if (needed == 0) {
        /* Delete slice */
        size_t cur;
        Py_ssize_t i;

        if (step < 0) {
            stop = start + 1;
            start = stop + step * (slicelength - 1) - 1;
            step = -step;
        }
        for (cur = start, i = 0; i < slicelength;
             cur += step, i++) {
            Py_ssize_t lim = step - 1;

            if (cur + step >= (size_t)Py_SIZE(self))
                lim = Py_SIZE(self) - cur - 1;
            memmove(self->ob_item + (cur - i) * itemsize,
                self->ob_item + (cur + 1) * itemsize,
                lim * itemsize);
        }
        cur = start + (size_t)slicelength * step;
        if (cur < (size_t)Py_SIZE(self)) {
            memmove(self->ob_item + (cur-slicelength) * itemsize,
                self->ob_item + cur * itemsize,
                (Py_SIZE(self) - cur) * itemsize);
        }
        if (array_resize(self, Py_SIZE(self) - slicelength) < 0)
            return -1;
        return 0;
    }
    else {
        size_t cur;
        Py_ssize_t i;

        if (needed != slicelength) {
            PyErr_Format(PyExc_ValueError,
                "attempt to assign array of size %zd "
                "to extended slice of size %zd",
                needed, slicelength);
            return -1;
        }
        for (cur = start, i = 0; i < slicelength;
             cur += step, i++) {
            memcpy(self->ob_item + cur * itemsize,
                   other->ob_item + i * itemsize,
                   itemsize);
        }
        return 0;
    }
}

_Py_VALUE_THUNK_ASSSUBSCRIPT(array_ass_subscr, array_ass_subscr_value)

static const _Py_ALIGNED_DEF(ALIGNOF_MAX_ALIGN_T, char) emptybuf[] = "";


static int
array_buffer_getbuf(PyObject *op, Py_buffer *view, int flags)
{
    if (view == NULL) {
        PyErr_SetString(PyExc_BufferError,
            "array_buffer_getbuf: view==NULL argument is obsolete");
        return -1;
    }

    arrayobject *self = arrayobject_CAST(op);
    view->buf = (void *)self->ob_item;
    view->obj = Py_NewRef(self);
    if (view->buf == NULL)
        view->buf = (void *)emptybuf;
    view->len = Py_SIZE(self) * self->ob_descr->itemsize;
    view->readonly = 0;
    view->ndim = 1;
    view->itemsize = self->ob_descr->itemsize;
    view->suboffsets = NULL;
    view->shape = NULL;
    if ((flags & PyBUF_ND)==PyBUF_ND) {
        view->shape = &((PyVarObject*)self)->ob_size;
    }
    view->strides = NULL;
    if ((flags & PyBUF_STRIDES)==PyBUF_STRIDES)
        view->strides = &(view->itemsize);
    view->format = NULL;
    view->internal = NULL;
    if ((flags & PyBUF_FORMAT) == PyBUF_FORMAT) {
        view->format = (char *)self->ob_descr->typecode;
    }

    self->ob_exports++;
    return 0;
}

static void
array_buffer_relbuf(PyObject *op, Py_buffer *Py_UNUSED(view))
{
    arrayobject *self = arrayobject_CAST(op);
    self->ob_exports--;
}

static PyObject *
array_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    array_state *state = find_array_state_by_type(type);
    const char *s;
    PyObject *initial = NULL, *it = NULL;
    const struct arraydescr *descr;

    if ((type == state->ArrayType ||
         type->tp_init == state->ArrayType->tp_init) &&
        !_PyArg_NoKeywords("array.array", kwds))
        return NULL;

    if (!PyArg_ParseTuple(args, "s|O:array", &s, &initial))
        return NULL;

    if (PySys_Audit("array.__new__", "sO",
                    s, initial ? initial : Py_None) < 0) {
        return NULL;
    }

    bool is_unicode = (strcmp(s, "w") == 0);

    if (initial && !is_unicode) {
        if (PyUnicode_Check(initial)) {
            PyErr_Format(PyExc_TypeError, "cannot use a str to initialize "
                         "an array with typecode '%s'", s);
            return NULL;
        }
        else if (array_Check(initial, state)) {
            const char *is = ((arrayobject*)initial)->ob_descr->typecode;
            if (strcmp(is, "w") == 0) {
                PyErr_Format(PyExc_TypeError, "cannot use a unicode array to "
                            "initialize an array with typecode '%s'", s);
                return NULL;
            }
        }
    }

    if (!(initial == NULL || PyList_Check(initial)
          || PyByteArray_Check(initial)
          || PyBytes_Check(initial)
          || PyTuple_Check(initial)
          || (is_unicode && PyUnicode_Check(initial))
          || (array_Check(initial, state)
              && strcmp(s, ((arrayobject*)initial)->ob_descr->typecode) == 0))) {
        it = _PyValue_GetIter(PyValue_FromObjectBorrow(initial));
        if (it == NULL)
            return NULL;
        /* We set initial to NULL so that the subsequent code
           will create an empty array of the appropriate type
           and afterwards we can use array_iter_extend to populate
           the array.
        */
        initial = NULL;
    }
    for (descr = descriptors; descr->typecode[0] != 0; descr++) {
        if (strcmp(descr->typecode, s) == 0) {
            PyObject *a;
            Py_ssize_t len;

            if (initial == NULL)
                len = 0;
            else if (PyList_Check(initial))
                len = PyList_GET_SIZE(initial);
            else if (PyTuple_Check(initial) || array_Check(initial, state))
                len = Py_SIZE(initial);
            else
                len = 0;

            a = newarrayobject_untracked(type, len, descr);
            if (a == NULL) {
                Py_XDECREF(it);
                return NULL;
            }

            if (len > 0 && !array_Check(initial, state)) {
                Py_ssize_t i;
                for (i = 0; i < len; i++) {
                    PyValue item = _PyValue_SequenceGetItem(
                        PyValue_FromObjectBorrow(initial), i);
                    if (PyValue_IsNull(item)) {
                        Py_DECREF(a);
                        Py_XDECREF(it);
                        return NULL;
                    }
                    int res = setarrayitem(a, i, PyValue_Borrow(item));
                    _PyValue_XCloseDraining(item);
                    if (res != 0) {
                        Py_DECREF(a);
                        Py_XDECREF(it);
                        return NULL;
                    }
                }
            }
            else if (initial != NULL && (PyByteArray_Check(initial) ||
                               PyBytes_Check(initial))) {
                PyObject *v;
                Py_buffer buffer;
                if (PyObject_GetBuffer(initial, &buffer, PyBUF_SIMPLE) != 0) {
                    Py_DECREF(a);
                    Py_XDECREF(it);
                    return NULL;
                }
                v = frombytes((arrayobject *)a, &buffer);
                if (v == NULL) {
                    Py_DECREF(a);
                    Py_XDECREF(it);
                    return NULL;
                }
                Py_DECREF(v);
            }
            else if (initial != NULL && PyUnicode_Check(initial))  {
                assert(strcmp(descr->typecode, "w") == 0);
                Py_ssize_t n = PyUnicode_GET_LENGTH(initial);
                Py_UCS4 *ustr = PyUnicode_AsUCS4Copy(initial);
                if (ustr == NULL) {
                    Py_DECREF(a);
                    Py_XDECREF(it);
                    return NULL;
                }

                arrayobject *self = (arrayobject *)a;
                // self->ob_item may be NULL but it is safe.
                PyMem_Free(self->ob_item);
                self->ob_item = (char *)ustr;
                Py_SET_SIZE(self, n);
                self->allocated = n;
            }
            else if (initial != NULL && array_Check(initial, state) && len > 0) {
                arrayobject *self = (arrayobject *)a;
                arrayobject *other = (arrayobject *)initial;
                memcpy(self->ob_item, other->ob_item, len * other->ob_descr->itemsize);
            }
            if (it != NULL) {
                if (array_iter_extend((arrayobject *)a, it) == -1) {
                    Py_DECREF(it);
                    Py_DECREF(a);
                    return NULL;
                }
                Py_DECREF(it);
            }
            // Track only once fully built.
            _PyObject_GC_TRACK(a);
            return a;
        }
    }
    Py_XDECREF(it);

    PyObject *sep = PyUnicode_FromString(", ");
    if (sep == NULL) {
        return NULL;
    }
    PyObject *msg = PyObject_CallMethod(sep, "join", "(O)", state->typecodes);
    Py_DECREF(sep);
    if (msg == NULL) {
        return NULL;
    }
    PyErr_Format(PyExc_ValueError, "bad typecode (must be: %S)", msg);
    Py_DECREF(msg);
    return NULL;
}


PyDoc_STRVAR(module_doc,
"This module defines an object type which can efficiently represent\n\
an array of basic values: characters, integers, floating-point\n\
numbers, complex numbers.  Arrays are sequence types and behave very much like lists,\n\
except that the type of objects stored in them is constrained.\n");

PyDoc_STRVAR(arraytype_doc,
"array(typecode [, initializer]) -> array\n\
\n\
Return a new array whose items are restricted by typecode, and\n\
initialized from the optional initializer value, which must be a list,\n\
string or iterable over elements of the appropriate type.\n\
\n\
Arrays represent basic values and behave very much like lists, except\n\
the type of objects stored in them is constrained. The type is specified\n\
at object creation time by using a type code, which is a string.\n\
The following type codes are defined:\n\
\n\
    Type code   C Type             Minimum size in bytes\n\
    'b'         signed integer     1\n\
    'B'         unsigned integer   1\n\
    'w'         Py_UCS4            4\n\
    'h'         signed integer     2\n\
    'H'         unsigned integer   2\n\
    'i'         signed integer     2\n\
    'I'         unsigned integer   2\n\
    'l'         signed integer     4\n\
    'L'         unsigned integer   4\n\
    'q'         signed integer     8 (see note)\n\
    'Q'         unsigned integer   8 (see note)\n\
    'e'         16-bit IEEE floats 2\n\
    'f'         floating-point     4\n\
    'd'         floating-point     8\n\
    'Zf'        float complex      8\n\
    'Zd'        double complex     16\n\
\n\
NOTE: The 'q' and 'Q' type codes are only available if the platform\n\
C compiler used to build Python supports 'long long', or, on Windows,\n\
'__int64'.\n\
\n\
Methods:\n\
\n\
append() -- append a new item to the end of the array\n\
buffer_info() -- return information giving the current memory info\n\
byteswap() -- byteswap all the items of the array\n\
count() -- return number of occurrences of an object\n\
extend() -- extend array by appending multiple elements from an iterable\n\
fromfile() -- read items from a file object\n\
fromlist() -- append items from the list\n\
frombytes() -- append items from the string\n\
index() -- return index of first occurrence of an object\n\
insert() -- insert a new item into the array at a provided position\n\
pop() -- remove and return item (default last)\n\
remove() -- remove first occurrence of an object\n\
reverse() -- reverse the order of the items in the array\n\
tofile() -- write all items to a file object\n\
tolist() -- return the array converted to an ordinary list\n\
tobytes() -- return the array converted to a string\n\
\n\
Attributes:\n\
\n\
typecode -- the typecode character used to create the array\n\
itemsize -- the length in bytes of one array item\n\
");

static PyObject *array_iter(PyObject *op);

static struct PyMemberDef array_members[] = {
    {"__weaklistoffset__", Py_T_PYSSIZET, offsetof(arrayobject, weakreflist), Py_READONLY},
    {NULL},
};

static PyType_Slot array_slots[] = {
    {Py_tp_dealloc, array_dealloc},
    {Py_tp_repr, array_repr},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_doc, (void *)arraytype_doc},
    {Py_tp_richcompare, array_richcompare},
    {Py_tp_iter, array_iter},
    {Py_tp_methods, array_methods},
    {Py_tp_members, array_members},
    {Py_tp_getset, array_getsets},
    {Py_tp_alloc, _PyType_AllocNoTrack},
    {Py_tp_new, array_new},
    {Py_tp_traverse, _PyObject_VisitType},

    /* as sequence */
    {Py_sq_length, array_length},
    {Py_sq_concat, array_concat},
    {Py_sq_repeat, array_repeat},
    {Py_sq_item, array_item},
    {_Py_value_item, array_item_value},
    {Py_sq_ass_item, array_ass_item},
    {_Py_value_ass_item, array_ass_item_value},
    {Py_sq_contains, array_contains},
    {_Py_value_contains, array_contains_value},
    {Py_sq_inplace_concat, array_inplace_concat},
    {Py_sq_inplace_repeat, array_inplace_repeat},

    /* as mapping */
    {Py_mp_length, array_length},
    {Py_mp_subscript, array_subscr},
    {_Py_value_subscript, array_subscr_value},
    {Py_mp_ass_subscript, array_ass_subscr},
    {_Py_value_ass_subscript, array_ass_subscr_value},

    /* as buffer */
    {Py_bf_getbuffer, array_buffer_getbuf},
    {Py_bf_releasebuffer, array_buffer_relbuf},

    {0, NULL},
};

static PyType_Spec array_spec = {
    .name = "array.array",
    .basicsize = sizeof(arrayobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE |
              Py_TPFLAGS_IMMUTABLETYPE | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_SEQUENCE),
    .slots = array_slots,
};

/*********************** Array Iterator **************************/

/*[clinic input]
class array.arrayiterator "arrayiterobject *" "find_array_state_by_type(type)->ArrayIterType"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=fb46d5ef98dd95ff]*/

static PyObject *
array_iter(PyObject *op)
{
    arrayobject *ao = arrayobject_CAST(op);
    array_state *state = find_array_state_by_type(Py_TYPE(ao));
    arrayiterobject *it;

    if (!array_Check(ao, state)) {
        PyErr_BadInternalCall();
        return NULL;
    }

    it = PyObject_GC_New(arrayiterobject, state->ArrayIterType);
    if (it == NULL)
        return NULL;

    it->ao = (arrayobject*)Py_NewRef(ao);
    it->index = 0;
    it->getitem = ao->ob_descr->getitem;
    PyObject_GC_Track(it);
    return (PyObject *)it;
}

static _PyStatusValue
arrayiter_next_value(PyObject *op)
{
    arrayiterobject *it = arrayiterobject_CAST(op);
    assert(it != NULL);
#ifndef NDEBUG
    array_state *state = find_array_state_by_type(Py_TYPE(it));
    assert(PyObject_TypeCheck(it, state->ArrayIterType));
#endif
    arrayobject *ao = it->ao;
    if (ao == NULL) {
        return (_PyStatusValue){0, PyValue_NULL};
    }
#ifndef NDEBUG
    assert(array_Check(ao, state));
#endif
    if (it->index < Py_SIZE(ao)) {
        PyValue item = (*it->getitem)(ao, it->index++);
        return (_PyStatusValue){PyValue_IsNull(item) ? -1 : 1, item};
    }
    it->ao = NULL;
    Py_DECREF(ao);
    return (_PyStatusValue){0, PyValue_NULL};
}

/* A failed box consumes the element. */
_Py_VALUE_THUNK_ITERNEXT(arrayiter_next, arrayiter_next_value)

static void
arrayiter_dealloc(PyObject *op)
{
    arrayiterobject *it = arrayiterobject_CAST(op);
    PyTypeObject *tp = Py_TYPE(it);
    PyObject_GC_UnTrack(it);
    Py_XDECREF(it->ao);
    PyObject_GC_Del(it);
    Py_DECREF(tp);
}

static int
arrayiter_traverse(PyObject *op, visitproc visit, void *arg)
{
    arrayiterobject *it = arrayiterobject_CAST(op);
    Py_VISIT(Py_TYPE(it));
    Py_VISIT(it->ao);
    return 0;
}

/*[clinic input]
array.arrayiterator.__reduce__

    cls: defining_class
    /

Return state information for pickling.
[clinic start generated code]*/

static PyValue
array_arrayiterator___reduce___impl(arrayiterobject *self, PyTypeObject *cls)
/*[clinic end generated code: output=9e6ee709cc29ca91 input=ac64e65a87ad452e]*/
{

    array_state *state = get_array_state_by_class(cls);
    assert(state != NULL);
    PyObject *func = _PyEval_GetBuiltin(state->str_iter);
    if (self->ao == NULL) {
        return _PyValue_FromObjectResult(Py_BuildValue("N(())", func));
    }
    return _PyValue_FromObjectResult(Py_BuildValue("N(O)n", func, self->ao, self->index));
}

/*[clinic input]
array.arrayiterator.__setstate__

    state: object
    /

Set state information for unpickling.
[clinic start generated code]*/

static PyValue
array_arrayiterator___setstate___impl(arrayiterobject *self,
                                      PyValueBorrow state)
/*[clinic end generated code: output=ca5bb51290a80618 input=f47d5ceda19e787b]*/
{
    PyObject *stateo = _PyValue_AsObjectAt(state, BOX_SITE_PARSER);
    if (stateo == NULL)
        return PyValue_NULL;
    Py_ssize_t index = _PyValue_IntAsSsize_t(PyValue_FromObjectBorrow(stateo));
    Py_DECREF(stateo);
    if (index == -1 && PyErr_Occurred())
        return PyValue_NULL;
    arrayobject *ao = self->ao;
    if (ao != NULL) {
        if (index < 0) {
            index = 0;
        }
        else if (index > Py_SIZE(ao)) {
            index = Py_SIZE(ao); /* iterator exhausted */
        }
        self->index = index;
    }
    return PyValue_None;
}

static PyMethodDef arrayiter_methods[] = {
    ARRAY_ARRAYITERATOR___REDUCE___METHODDEF
    ARRAY_ARRAYITERATOR___SETSTATE___METHODDEF
    {NULL, NULL} /* sentinel */
};

static PyType_Slot arrayiter_slots[] = {
    {Py_tp_dealloc, arrayiter_dealloc},
    {Py_tp_getattro, PyObject_GenericGetAttr},
    {Py_tp_traverse, arrayiter_traverse},
    {Py_tp_iter, PyObject_SelfIter},
    {Py_tp_iternext, arrayiter_next},
    {_Py_value_iternext, arrayiter_next_value},
    {Py_tp_methods, arrayiter_methods},
    {0, NULL},
};

static PyType_Spec arrayiter_spec = {
    .name = "array.arrayiterator",
    .basicsize = sizeof(arrayiterobject),
    .flags = (Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC |
              Py_TPFLAGS_DISALLOW_INSTANTIATION | Py_TPFLAGS_IMMUTABLETYPE),
    .slots = arrayiter_slots,
};


/*********************** Install Module **************************/

static int
array_traverse(PyObject *module, visitproc visit, void *arg)
{
    array_state *state = get_array_state(module);
    Py_VISIT(state->ArrayType);
    Py_VISIT(state->ArrayIterType);
    Py_VISIT(state->array_reconstructor);
    Py_VISIT(state->typecodes);
    return 0;
}

static int
array_clear(PyObject *module)
{
    array_state *state = get_array_state(module);
    Py_CLEAR(state->ArrayType);
    Py_CLEAR(state->ArrayIterType);
    Py_CLEAR(state->array_reconstructor);
    Py_CLEAR(state->str_read);
    Py_CLEAR(state->str_write);
    Py_CLEAR(state->str___dict__);
    Py_CLEAR(state->str_iter);
    Py_CLEAR(state->typecodes);
    return 0;
}

static void
array_free(void *module)
{
    (void)array_clear((PyObject *)module);
}

/* No functions in array module. */
static PyMethodDef a_methods[] = {
    ARRAY__ARRAY_RECONSTRUCTOR_METHODDEF
    {NULL, NULL, 0, NULL}        /* Sentinel */
};

#define CREATE_TYPE(module, type, spec)                                  \
do {                                                                     \
    type = (PyTypeObject *)PyType_FromModuleAndSpec(module, spec, NULL); \
    if (type == NULL) {                                                  \
        return -1;                                                       \
    }                                                                    \
} while (0)

#define ADD_INTERNED(state, string)                      \
do {                                                     \
    PyObject *tmp = PyUnicode_InternFromString(#string); \
    if (tmp == NULL) {                                   \
        return -1;                                       \
    }                                                    \
    state->str_ ## string = tmp;                         \
} while (0)

static int
array_modexec(PyObject *m)
{
    array_state *state = get_array_state(m);
    PyObject *typecodes;
    const struct arraydescr *descr;

    state->array_reconstructor = NULL;
    /* Add interned strings */
    ADD_INTERNED(state, read);
    ADD_INTERNED(state, write);
    ADD_INTERNED(state, __dict__);
    ADD_INTERNED(state, iter);

    CREATE_TYPE(m, state->ArrayType, &array_spec);
    _PyType_EnableDirectBufferStore(state->ArrayType);
    _PyType_EnableDirectBufferLoad(state->ArrayType);
    CREATE_TYPE(m, state->ArrayIterType, &arrayiter_spec);
    Py_SET_TYPE(state->ArrayIterType, &PyType_Type);

    // Older undocumented alias:
    if (PyModule_AddObjectRef(m, "ArrayType",
                              (PyObject *)state->ArrayType) < 0) {
        return -1;
    }

    PyObject *mutablesequence = PyImport_ImportModuleAttrString(
            "collections.abc", "MutableSequence");
    if (!mutablesequence) {
        return -1;
    }
    PyObject *res = PyObject_CallMethod(mutablesequence, "register", "O",
                                        (PyObject *)state->ArrayType);
    Py_DECREF(mutablesequence);
    if (!res) {
        return -1;
    }
    Py_DECREF(res);

    if (PyModule_AddType(m, state->ArrayType) < 0) {
        return -1;
    }

    typecodes = PyList_New(0);
    if (typecodes == NULL) {
        return -1;
    }
    for (descr = descriptors; descr->typecode[0] != 0; descr++) {
        PyObject *typecode = PyUnicode_DecodeASCII(descr->typecode, strlen(descr->typecode), NULL);
        if (typecode == NULL) {
            Py_DECREF(typecodes);
            return -1;
        }
        int res = PyList_AppendValue(typecodes, PyValue_FromObjectBorrow(typecode));
        Py_DECREF(typecode);
        if (res < 0) {
            Py_DECREF(typecodes);
            return -1;
        }
    }
    PyObject *tuple = PyList_AsTuple(typecodes);
    Py_DECREF(typecodes);
    if (tuple == NULL) {
        return -1;
    }
    state->typecodes = Py_NewRef(tuple);
    if (PyModule_Add(m, "typecodes", tuple) < 0) {
        return -1;
    }

    return 0;
}

static PyModuleDef_Slot arrayslots[] = {
    _Py_ABI_SLOT,
    {Py_mod_exec, array_modexec},
    {Py_mod_multiple_interpreters, Py_MOD_PER_INTERPRETER_GIL_SUPPORTED},
    {Py_mod_gil, Py_MOD_GIL_NOT_USED},
    {0, NULL}
};


static struct PyModuleDef arraymodule = {
    .m_base = PyModuleDef_HEAD_INIT,
    .m_name = "array",
    .m_size = sizeof(array_state),
    .m_doc = module_doc,
    .m_methods = a_methods,
    .m_slots = arrayslots,
    .m_traverse = array_traverse,
    .m_clear = array_clear,
    .m_free = array_free,
};


PyMODINIT_FUNC
PyInit_array(void)
{
    return PyModuleDef_Init(&arraymodule);
}
