/* The build's side of the reference evaluator (Tools/cases_generator/rop_eval.py):
 * the numbers its models name, and a call of the C function of any row that
 * has one, through the generated table (rop_eval_table.c.h).  Words, integers
 * and addresses are Python ints taken modulo 2**64; a double is passed as its
 * bits. */

#include "parts.h"

#include "pycore_attr_recipe.h"
#include "pycore_ceval.h"
#include "pycore_code.h"
#include "pycore_dict.h"
#include "pycore_emscripten_signal.h"
#include "pycore_floatobject.h"
#include "pycore_frame.h"
#include "pycore_interpframe.h"
#include "pycore_list.h"
#include "pycore_long.h"
#include "pycore_object.h"
#include "pycore_pystate.h"
#include "pycore_range.h"
#include "pycore_rop_metadata.h"
#include "pycore_rop_rows.h"
#include "pycore_tuple.h"
#include "pycore_value.h"
#include "../../Python/ceval_shared.h"

#include <stddef.h>
#include <string.h>

static double
rop_double(uint64_t bits)
{
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
}

static uint64_t
rop_bits(double d)
{
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    return bits;
}

/* The first word of a struct that a row returns by value or writes through
 * its last parameter: a recipe or a span of items, which the evaluator treats
 * as one opaque value */
static uint64_t
rop_struct_word(const void *p, size_t size)
{
    uint64_t w = 0;
    memcpy(&w, p, size < sizeof w ? size : sizeof w);
    return w;
}

#include "rop_eval_table.c.h"

static PyObject *
numbers(const _RopNumber *table, size_t n, bool word)
{
    PyObject *dict = PyDict_New();
    if (dict == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        PyObject *v = word ? PyLong_FromUnsignedLongLong((uint64_t)table[i].value)
                           : PyLong_FromLongLong(table[i].value);
        if (v == NULL || PyDict_SetItemString(dict, table[i].name, v) < 0) {
            Py_XDECREF(v);
            Py_DECREF(dict);
            return NULL;
        }
        Py_DECREF(v);
    }
    return dict;
}

/* rop_build() -> (constants, enums, symbols, offsets, sizes) */
static PyObject *
rop_build(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    PyObject *k = numbers(rop_constants, Py_ARRAY_LENGTH(rop_constants), true);
    PyObject *e = numbers(rop_enum_members, Py_ARRAY_LENGTH(rop_enum_members), false);
    PyObject *s = numbers(rop_symbols, Py_ARRAY_LENGTH(rop_symbols), true);
    PyObject *off = PyDict_New(), *size = PyDict_New();
    if (k == NULL || e == NULL || s == NULL || off == NULL || size == NULL) {
        goto error;
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rop_members); i++) {
        PyObject *o = PyLong_FromLongLong(rop_members[i].offset);
        PyObject *z = PyLong_FromLongLong(rop_members[i].size);
        int bad = o == NULL || z == NULL ||
                  PyDict_SetItemString(off, rop_members[i].name, o) < 0 ||
                  PyDict_SetItemString(size, rop_members[i].name, z) < 0;
        Py_XDECREF(o);
        Py_XDECREF(z);
        if (bad) {
            goto error;
        }
    }
    return Py_BuildValue("(NNNNN)", k, e, s, off, size);
error:
    Py_XDECREF(k);
    Py_XDECREF(e);
    Py_XDECREF(s);
    Py_XDECREF(off);
    Py_XDECREF(size);
    return NULL;
}

/* rop_leaf_names() -> the rows that rop_leaf() calls */
static PyObject *
rop_leaf_names(PyObject *Py_UNUSED(module), PyObject *Py_UNUSED(ignored))
{
    PyObject *list = PyList_New(0);
    for (size_t i = 0; list != NULL && i < Py_ARRAY_LENGTH(rop_leaves); i++) {
        PyObject *name = PyUnicode_FromString(rop_leaves[i].row);
        if (name == NULL || PyList_Append(list, name) < 0) {
            Py_XDECREF(name);
            Py_CLEAR(list);
            break;
        }
        Py_DECREF(name);
    }
    return list;
}

/* rop_leaf(row, args) -> (case index, payload): the C function of the row
 * called with the words in args, which has as many as the row passes */
static PyObject *
rop_leaf(PyObject *Py_UNUSED(module), PyObject *args)
{
    const char *row;
    PyObject *words;
    if (!PyArg_ParseTuple(args, "sO!", &row, &PyTuple_Type, &words)) {
        return NULL;
    }
    for (size_t i = 0; i < Py_ARRAY_LENGTH(rop_leaves); i++) {
        if (strcmp(rop_leaves[i].row, row) != 0) {
            continue;
        }
        if (PyTuple_GET_SIZE(words) != rop_leaves[i].nin) {
            PyErr_Format(PyExc_TypeError, "%s takes %d arguments", row, rop_leaves[i].nin);
            return NULL;
        }
        uint64_t in[16] = {0}, out[8] = {0};
        for (Py_ssize_t j = 0; j < rop_leaves[i].nin && j < 16; j++) {
            PyObject *item = PySequence_GetItem(words, j);
            if (item == NULL) {
                return NULL;
            }
            in[j] = PyLong_AsUnsignedLongLongMask(item);
            Py_DECREF(item);
            if (in[j] == (uint64_t)-1 && PyErr_Occurred()) {
                return NULL;
            }
        }
        int c = rop_leaves[i].fn(in, out);
        PyObject *payload = PyTuple_New(8);
        if (payload == NULL) {
            return NULL;
        }
        for (int j = 0; j < 8; j++) {
            PyTuple_SET_ITEM(payload, j, PyLong_FromUnsignedLongLong(out[j]));
        }
        return Py_BuildValue("(iN)", c, payload);
    }
    PyErr_Format(PyExc_KeyError, "no leaf %s", row);
    return NULL;
}

static PyMethodDef test_methods[] = {
    {"rop_build", rop_build, METH_NOARGS},
    {"rop_leaf_names", rop_leaf_names, METH_NOARGS},
    {"rop_leaf", rop_leaf, METH_VARARGS},
    {NULL},
};

int
_PyTestInternalCapi_Init_RopEval(PyObject *mod)
{
    return PyModule_AddFunctions(mod, test_methods);
}
