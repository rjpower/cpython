/* Frame object implementation */

#include "Python.h"
#include "pycore_cell.h"          // _PyCell_GetValue()
#include "pycore_ceval.h"         // _PyEval_SetOpcodeTrace()
#include "pycore_code.h"          // CO_FAST_LOCAL
#include "pycore_dict.h"          // _PyDict_LoadBuiltinsFromGlobals()
#include "pycore_descrobject.h"   // _Py_VALUE_GETTER()
#include "pycore_frame.h"         // PyFrameObject
#include "pycore_frame_jump.h"    // _PyFrameJump_Plan()
#include "pycore_function.h"      // _PyFunction_FromConstructor()
#include "pycore_genobject.h"     // _PyGen_GetGeneratorFromFrame()
#include "pycore_interpframe.h"   // _PyFrame_GetLocalsArray()
#include "pycore_ir_source.h"
#include "pycore_ir_outcomes.h"
#include "pycore_rop_metadata.h"   // ROP_HANDLER_SaveLocal_Take
#include "pycore_ir_exception.h"
#include "pycore_list.h"          // _PyList_AppendTakeRef()
#include "pycore_long_value.h"    // _PyValue_AsLongAndOverflow()
#include "pycore_modsupport.h"    // _PyArg_CheckPositional()
#include "pycore_object.h"        // _PyObject_GC_UNTRACK()
#include "pycore_opcode_utils.h"
#include "pycore_opcode_metadata.h" // _PyOpcode_Caches
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_LOAD_UINT64_RELAXED()
#include "pycore_setobject.h"     // PySet_AddValue()
#include "pycore_tstate.h"
#include "pycore_tuple.h"         // _PyTuple_FromPair
#include "pycore_unicodeobject.h" // _PyUnicode_Equal()
#include "pycore_value_ops.h"     // _PyValue_GetItem()
#include "pycore_value_api.h"     // _PyValue_AsObjectAt()
#include "pycore_weakref.h"       // FT_CLEAR_WEAKREFS()

#include "frameobject.h"          // PyFrameLocalsProxyObject
#include "opcode.h"               // EXTENDED_ARG

#include "clinic/frameobject.c.h"


#define PyFrameObject_CAST(op)  \
    (assert(PyObject_TypeCheck((op), &PyFrame_Type)), (PyFrameObject *)(op))

#define PyFrameLocalsProxyObject_CAST(op)                           \
    (                                                               \
        assert(PyObject_TypeCheck((op), &PyFrameLocalsProxy_Type)), \
        (PyFrameLocalsProxyObject *)(op)                            \
    )

#define OFF(x) offsetof(PyFrameObject, x)

/*[clinic input]
value_emission
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=eb7b17088bfd7215]*/

/*[clinic input]
class frame "PyFrameObject *" "&PyFrame_Type"
[clinic start generated code]*/
/*[clinic end generated code: output=da39a3ee5e6b4b0d input=2d1dbf2e06cf351f]*/


// Returns a new reference, or NULL if the variable is unset. Boxing an
// inline value can fail, which returns NULL with an exception set.
static PyObject *
framelocalsproxy_getval(_PyInterpreterFrame *frame, PyCodeObject *co, int i)
{
    PyValue *fast = _PyFrame_GetLocalsArray(frame);
    _PyLocals_Kind kind = _PyLocals_GetKind(co->co_localspluskinds, i);

    if (PyValue_IsInline(fast[i])) {
        return _PyValue_AsObjectAt(fast[i], BOX_SITE_FRAME);
    }
    PyObject *value = PyValue_AsKnownObjectBorrow(fast[i]);
    PyObject *cell = NULL;

    if (value == NULL) {
        return NULL;
    }

    if (kind == CO_FAST_FREE || kind & CO_FAST_CELL) {
        // The cell was set when the frame was created from
        // the function's closure.
        // GH-128396: With PEP 709, it's possible to have a fast variable in
        // an inlined comprehension that has the same name as the cell variable
        // in the frame, where the `kind` obtained from frame can not guarantee
        // that the variable is a cell.
        // If the variable is not a cell, we are okay with it and we can simply
        // return the value.
        if (PyCell_Check(value)) {
            cell = value;
        }
    }

    if (cell != NULL) {
        PyValue cv = _PyCell_GetValue((PyCellObject *)cell);
        value = PyValue_IsNull(cv) ? NULL : _PyValue_AsObjectAt(cv, BOX_SITE_CELL);
        PyValue_XCLOSE(cv);
    }
    else {
        Py_XINCREF(value);
    }

    if (value == NULL) {
        return NULL;
    }

    return value;
}

static bool
framelocalsproxy_hasval(_PyInterpreterFrame *frame, PyCodeObject *co, int i)
{
    if (PyValue_IsInline(_PyFrame_GetLocalsArray(frame)[i])) {
        return true;
    }
    PyObject *value = framelocalsproxy_getval(frame, co, i);
    if (value == NULL) {
        return false;
    }
    Py_DECREF(value);
    return true;
}

static int
framelocalsproxy_is_first_occurrence(PyObject *seen, PyObject *name)
{
    int found = _PySet_ContainsValue((PySetObject *)seen, PyValue_FromObjectBorrow(name));
    if (found < 0) {
        return -1;
    }
    if (found) {
        return 0;
    }
    if (_PySet_AddValue((PySetObject *)seen, PyValue_FromObjectBorrow(name)) < 0) {
        return -1;
    }
    return 1;
}

static int
framelocalsproxy_getkeyindex(PyFrameObject *frame, PyObject *key, bool read, PyObject **value_ptr)
{
    /*
     * Returns -2 (!) if an error occurred; exception will be set.
     * Returns the fast locals index of the key on success:
     *   - if read == true, returns the index if the value is not NULL
     *   - if read == false, returns the index if the value is not hidden
     * Otherwise returns -1.
     *
     * If read == true and value_ptr is not NULL, *value_ptr is set to
     * the value of the key if it is found (with a new reference).
     */

    // value_ptr should only be given if we are reading the value
    assert(read || value_ptr == NULL);

    PyCodeObject *co = _PyFrame_GetCode(frame->f_frame);

    // Ensure that the key is hashable.
    Py_hash_t key_hash = _PyValue_Hash(PyValue_FromObjectBorrow(key));
    if (key_hash == -1) {
        return -2;
    }

    bool found = false;

    // We do 2 loops here because it's highly possible the key is interned
    // and we can do a pointer comparison.
    for (int i = 0; i < co->co_nlocalsplus; i++) {
        PyObject *name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
        if (name == key) {
            if (read) {
                PyObject *value = framelocalsproxy_getval(frame->f_frame, co, i);
                if (value != NULL) {
                    if (value_ptr != NULL) {
                        *value_ptr = value;
                    }
                    else {
                        Py_DECREF(value);
                    }
                    return i;
                }
                if (PyErr_Occurred()) {
                    return -2;
                }
            } else {
                if (!(_PyLocals_GetKind(co->co_localspluskinds, i) & CO_FAST_HIDDEN)) {
                    return i;
                }
            }
            found = true;
        }
    }
    if (found) {
        // This is an attempt to read an unset local variable or
        // write to a variable that is hidden from regular write operations
        return -1;
    }
    // This is unlikely, but we need to make sure. This means the key
    // is not interned.
    for (int i = 0; i < co->co_nlocalsplus; i++) {
        PyObject *name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
        Py_hash_t name_hash = _PyValue_Hash(PyValue_FromObjectBorrow(name));
        assert(name_hash != -1);  // keys are exact unicode
        if (name_hash != key_hash) {
            continue;
        }
        int same = _PyValue_RichCompareBool(PyValue_FromObjectBorrow(name), PyValue_FromObjectBorrow(key), Py_EQ);
        if (same < 0) {
            return -2;
        }
        if (same) {
            if (read) {
                PyObject *value = framelocalsproxy_getval(frame->f_frame, co, i);
                if (value != NULL) {
                    if (value_ptr != NULL) {
                        *value_ptr = value;
                    }
                    else {
                        Py_DECREF(value);
                    }
                    return i;
                }
                if (PyErr_Occurred()) {
                    return -2;
                }
            } else {
                if (!(_PyLocals_GetKind(co->co_localspluskinds, i) & CO_FAST_HIDDEN)) {
                    return i;
                }
            }
        }
    }

    return -1;
}

static PyObject *
framelocalsproxy_getitem(PyObject *self, PyObject *key)
{
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;
    PyObject *value = NULL;

    int i = framelocalsproxy_getkeyindex(frame, key, true, &value);
    if (i == -2) {
        return NULL;
    }
    if (i >= 0) {
        assert(value != NULL);
        return value;
    }
    assert(value == NULL);

    // Okay not in the fast locals, try extra locals

    /* frame.clear() from a key's __eq__ can drop f_extra_locals; the
     * lookup borrows its dictionary, so pin it here. */
    PyObject *extra = Py_XNewRef(frame->f_extra_locals);
    if (extra != NULL) {
        PyValue ev;
        int found = _PyDict_GetValue((PyDictObject *)extra, PyValue_FromObjectBorrow(key), &ev);
        Py_DECREF(extra);
        if (found < 0) {
            return NULL;
        }
        if (!PyValue_IsNull(ev)) {
            value = _PyValue_AsObjectAt(ev, BOX_SITE_DICT);
            PyValue_CLOSE(ev);
            return value;
        }
    }

    PyErr_Format(PyExc_KeyError, "local variable '%R' is not defined", key);
    return NULL;
}

/* Whether a frame has an operation in flight: it is on a thread's frame
 * chain (its own C call, a callee's or another thread's write), or it is a
 * running generator.  A created or suspended generator and a finished frame
 * have none: a suspension ends every borrow an operation held. */
static bool
frame_is_waiting(_PyInterpreterFrame *frame)
{
    if (frame->owner == FRAME_OWNED_BY_THREAD) {
        return true;
    }
    if (frame->owner == FRAME_OWNED_BY_GENERATOR) {
        PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame);
        return FT_ATOMIC_LOAD_INT8_RELAXED(gen->gi_frame_state) == FRAME_EXECUTING;
    }
    assert(frame->owner == FRAME_OWNED_BY_FRAME_OBJECT);
    return false;
}

/* Append old, a strong reference, to the parked owners of f.  Writers on
 * other threads park on the same frame, so the array changes under the frame
 * object's critical section. */
static int
frame_park(PyFrameObject *f, PyObject *old)
{
    int res = 0;
    Py_BEGIN_CRITICAL_SECTION(f);
    _PyFrameParked *parked = f->f_parked;
    Py_ssize_t length = parked == NULL ? 0 : parked->length;
    if (parked == NULL || length == parked->size) {
        Py_ssize_t size = parked == NULL ? 4 : parked->size * 2;
        _PyFrameParked *grown = PyMem_Realloc(
            parked, offsetof(_PyFrameParked, items) + size * sizeof(PyObject *));
        if (grown == NULL) {
            res = -1;
        }
        else {
            grown->length = length;
            grown->size = size;
            f->f_parked = parked = grown;
        }
    }
    if (res == 0) {
        parked->items[parked->length++] = old;
    }
    Py_END_CRITICAL_SECTION();
    return res;
}

_PyFrameParked *
_PyFrame_TakeParked(PyFrameObject *f)
{
    _PyFrameParked *parked;
    Py_BEGIN_CRITICAL_SECTION(f);
    parked = f->f_parked;
    f->f_parked = NULL;
    Py_END_CRITICAL_SECTION();
    return parked;
}

void
_PyFrame_CloseParked(_PyFrameParked *parked)
{
    if (parked == NULL) {
        return;
    }
    for (Py_ssize_t i = 0; i < parked->length; i++) {
        Py_DECREF(parked->items[i]);
    }
    PyMem_Free(parked);
}

void
_PyFrame_ClosePolledParked(PyThreadState *tstate)
{
    _PyInterpreterFrame *frame = tstate->current_frame;
    if (frame == NULL || frame->owner >= FRAME_OWNED_BY_INTERPRETER) {
        return;
    }
    PyFrameObject *f = FT_ATOMIC_LOAD_PTR_RELAXED(frame->frame_obj);
    if (f != NULL && FT_ATOMIC_LOAD_PTR_RELAXED(f->f_parked) != NULL) {
        _PyFrame_CloseParked(_PyFrame_TakeParked(f));
    }
}

/* Replace the value of the home at *home.  A waiting frame's operation may
 * still read the old value, so its owner is parked on the frame object, and
 * the frame is marked disturbed; otherwise the old value is released at
 * once.  The frame's next poll, which is between its words, closes what it
 * parked.  On failure (no memory to park) nothing changes. */
static int
frame_write_home(PyFrameObject *f, PyValue *home, PyObject *value)
{
    PyValue old = *home;
    bool waiting = frame_is_waiting(f->f_frame);
    if (waiting) {
        _PyFrame_PromoteBorrowedAbove(_PyThreadState_GET(), f->f_frame, true);
    }
    if (waiting && PyValue_IsObject(old)
        && !_Py_IsImmortal(PyValue_AsKnownObjectBorrow(old)))
    {
        if (frame_park(f, PyValue_AsKnownObjectBorrow(old)) < 0) {
            PyErr_NoMemory();
            return -1;
        }
        /* The park holds the home's count */
        old = PyValue_NULL;
        _Py_set_eval_breaker_bit(_PyThreadState_GET(), _PY_FRAME_PARKED_BIT);
    }
    *home = PyValue_XDUP(PyValue_FromObjectBorrow(value));
    if (waiting) {
        /* After the home store: compiled code that sees the bit rereads
         * the home */
        _Py_atomic_or_uint8(&f->f_frame->flags, _PyFRAME_F_DISTURBED);
    }
    /* The home's write is done before a finalizer can look at the frame */
    PyValue_XCLOSE(old);
    return 0;
}

static int
framelocalsproxy_setitem(PyObject *self, PyObject *key, PyObject *value)
{
    /* Merge locals into fast locals */
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;
    PyValue *fast = _PyFrame_GetLocalsArray(frame->f_frame);
    PyCodeObject *co = _PyFrame_GetCode(frame->f_frame);

    int i = framelocalsproxy_getkeyindex(frame, key, false, NULL);
    if (i == -2) {
        return -1;
    }
    if (i >= 0) {
        if (value == NULL) {
            PyErr_SetString(PyExc_ValueError, "cannot remove local variables from FrameLocalsProxy");
            return -1;
        }

        _PyLocals_Kind kind = _PyLocals_GetKind(co->co_localspluskinds, i);
        PyValueBorrow oldvalue = PyValue_Borrow(fast[i]);
        PyObject *cell = NULL;
        if (kind == CO_FAST_FREE) {
            // The cell was set when the frame was created from
            // the function's closure.
            assert(!PyValue_IsNull(oldvalue) && PyCell_Check(PyValue_AsKnownObjectBorrow(oldvalue)));
            cell = PyValue_AsKnownObjectBorrow(oldvalue);
        } else if (kind & CO_FAST_CELL && PyValue_IsObject(oldvalue)) {
            PyObject *as_obj = PyValue_AsKnownObjectBorrow(oldvalue);
            if (PyCell_Check(as_obj)) {
                cell = as_obj;
            }
        }
        if (cell != NULL) {
            if (frame_is_waiting(frame->f_frame)) {
                _PyFrame_PromoteBorrowedAbove(_PyThreadState_GET(), frame->f_frame, true);
            }
            PyValue replacement = value == NULL ? PyValue_NULL :
                PyValue_XDUP(PyValue_FromObjectBorrow(value));
            _PyCell_SetValue((PyCellObject *)cell, replacement);
        } else if (PyValue_IsInline(oldvalue)
                   || value != PyValue_AsKnownObjectBorrow(oldvalue)) {
            if (frame_write_home(frame, &fast[i], value) < 0) {
                return -1;
            }
        }
        return 0;
    }

    // Okay not in the fast locals, try extra locals

    PyObject *extra = frame->f_extra_locals;

    if (extra == NULL) {
        if (value == NULL) {
            _PyErr_SetKeyError(key);
            return -1;
        }
        extra = PyDict_New();
        if (extra == NULL) {
            return -1;
        }
        frame->f_extra_locals = extra;
    }

    assert(PyDict_Check(extra));

    if (value == NULL) {
        return _PyDict_DelValue((PyDictObject *)extra, PyValue_FromObjectBorrow(key));
    } else {
        return _PyDict_SetValue((PyDictObject *)extra, PyValue_FromObjectBorrow(key), PyValue_FromObjectBorrow(value));
    }
}

static int
framelocalsproxy_merge(PyObject* self, PyObject* other)
{
    if (!PyDict_Check(other) && !PyFrameLocalsProxy_Check(other)) {
        return -1;
    }

    PyObject *keys = _PyValue_MappingKeys(PyValue_FromObjectBorrow(other));
    if (keys == NULL) {
        return -1;
    }

    PyObject *iter = _PyValue_GetIter(PyValue_FromObjectBorrow(keys));
    Py_DECREF(keys);
    if (iter == NULL) {
        return -1;
    }

    PyObject *key = NULL;
    PyObject *value = NULL;

    while ((key = PyIter_Next(iter)) != NULL) {
        PyValue value_v = _PyValue_GetItem(PyValue_FromObjectBorrow(other),
                                           PyValue_FromObjectBorrow(key));
        value = PyValue_IsNull(value_v) ? NULL
              : _PyValue_AsObjectStealAt(value_v, BOX_SITE_FRAME);
        if (value == NULL) {
            Py_DECREF(key);
            Py_DECREF(iter);
            return -1;
        }

        if (framelocalsproxy_setitem(self, key, value) < 0) {
            Py_DECREF(key);
            Py_DECREF(value);
            Py_DECREF(iter);
            return -1;
        }

        Py_DECREF(key);
        Py_DECREF(value);
    }

    Py_DECREF(iter);

    if (PyErr_Occurred()) {
        return -1;
    }

    return 0;
}

static PyObject *
framelocalsproxy_keys(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;
    PyCodeObject *co = _PyFrame_GetCode(frame->f_frame);
    PyObject *names = PyList_New(0);
    if (names == NULL) {
        return NULL;
    }
    // An inlined comprehension cell can share a name with a free var.
    PyObject *seen = PySet_New(NULL);
    if (seen == NULL) {
        Py_DECREF(names);
        return NULL;
    }

    for (int i = 0; i < co->co_nlocalsplus; i++) {
        if (framelocalsproxy_hasval(frame->f_frame, co, i)) {
            PyObject *name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
            int first = framelocalsproxy_is_first_occurrence(seen, name);
            if (first < 0) {
                goto error;
            }
            if (first) {
                if (_PyList_AppendValue((PyListObject *)names, PyValue_FromObjectBorrow(name)) < 0) {
                    goto error;
                }
            }
        }
    }
    Py_DECREF(seen);

    // Iterate through the extra locals
    if (frame->f_extra_locals) {
        assert(PyDict_Check(frame->f_extra_locals));

        Py_ssize_t i = 0;
        PyValue key = PyValue_NULL;
        PyValue value = PyValue_NULL;

        int rc;
        while ((rc = _PyDict_NextValue((PyDictObject *)frame->f_extra_locals, &i, &key, &value, NULL)) > 0) {
            int err = _PyList_AppendValue((PyListObject *)names, key);
            PyValue_CLOSE(key);
            PyValue_CLOSE(value);
            if (err < 0) {
                Py_DECREF(names);
                return NULL;
            }
        }
        if (rc < 0) {
            Py_DECREF(names);
            return NULL;
        }
    }

    return names;

error:
    Py_DECREF(seen);
    Py_DECREF(names);
    return NULL;
}

static void
framelocalsproxy_dealloc(PyObject *self)
{
    PyFrameLocalsProxyObject *proxy = PyFrameLocalsProxyObject_CAST(self);
    PyObject_GC_UnTrack(self);
    Py_CLEAR(proxy->frame);
    Py_TYPE(self)->tp_free(self);
}

static PyObject *
framelocalsproxy_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
    if (PyTuple_GET_SIZE(args) != 1) {
        PyErr_Format(PyExc_TypeError,
                     "FrameLocalsProxy expected 1 argument, got %zd",
                     PyTuple_GET_SIZE(args));
        return NULL;
    }
    PyValueBorrow item_value = PyTuple_GET_VALUE(args, 0);
    if (!PyValue_IsObject(item_value) ||
        !PyFrame_Check(PyValue_AsKnownObjectBorrow(item_value))) {
        PyErr_Format(PyExc_TypeError, "expect frame, not %.200s",
                     PyValue_TYPE(item_value)->tp_name);
        return NULL;
    }
    PyObject *item = PyValue_AsKnownObjectBorrow(item_value);
    PyFrameObject *frame = (PyFrameObject*)item;

    if (kwds != NULL && PyDict_Size(kwds) != 0) {
        PyErr_SetString(PyExc_TypeError,
                        "FrameLocalsProxy takes no keyword arguments");
        return 0;
    }

    PyFrameLocalsProxyObject *self = (PyFrameLocalsProxyObject *)type->tp_alloc(type, 0);
    if (self == NULL) {
        return NULL;
    }

    ((PyFrameLocalsProxyObject*)self)->frame = (PyFrameObject*)Py_NewRef(frame);

    return (PyObject *)self;
}

static int
framelocalsproxy_tp_clear(PyObject *self)
{
    PyFrameLocalsProxyObject *proxy = PyFrameLocalsProxyObject_CAST(self);
    Py_CLEAR(proxy->frame);
    return 0;
}

static int
framelocalsproxy_visit(PyObject *self, visitproc visit, void *arg)
{
    PyFrameLocalsProxyObject *proxy = PyFrameLocalsProxyObject_CAST(self);
    Py_VISIT(proxy->frame);
    return 0;
}

static PyObject *
framelocalsproxy_iter(PyObject *self)
{
    PyObject* keys = framelocalsproxy_keys(self, NULL);
    if (keys == NULL) {
        return NULL;
    }

    PyObject* iter = _PyValue_GetIter(PyValue_FromObjectBorrow(keys));
    Py_XDECREF(keys);

    return iter;
}

static PyObject *
framelocalsproxy_richcompare(PyObject *lhs, PyObject *rhs, int op)
{
    PyFrameLocalsProxyObject *self = PyFrameLocalsProxyObject_CAST(lhs);
    if (PyFrameLocalsProxy_Check(rhs)) {
        PyFrameLocalsProxyObject *other = (PyFrameLocalsProxyObject *)rhs;
        bool result = self->frame == other->frame;
        if (op == Py_EQ) {
            return PyBool_FromLong(result);
        } else if (op == Py_NE) {
            return PyBool_FromLong(!result);
        }
    } else if (PyDict_Check(rhs)) {
        PyObject *dct = PyDict_New();
        if (dct == NULL) {
            return NULL;
        }

        if (PyDict_Update(dct, lhs) < 0) {
            Py_DECREF(dct);
            return NULL;
        }

        PyValue result_v = _PyValue_RichCompare(PyValue_FromObjectBorrow(dct),
                                                PyValue_FromObjectBorrow(rhs), op);
        Py_DECREF(dct);
        return PyValue_IsNull(result_v) ? NULL
             : _PyValue_AsObjectStealAt(result_v, BOX_SITE_COMPARE);
    }

    Py_RETURN_NOTIMPLEMENTED;
}

static PyObject *
framelocalsproxy_repr(PyObject *self)
{
    int i = Py_ReprEnter(self);
    if (i != 0) {
        return i > 0 ? PyUnicode_FromString("{...}") : NULL;
    }

    PyObject *dct = PyDict_New();
    if (dct == NULL) {
        Py_ReprLeave(self);
        return NULL;
    }

    if (PyDict_Update(dct, self) < 0) {
        Py_DECREF(dct);
        Py_ReprLeave(self);
        return NULL;
    }

    PyObject *repr = _PyValue_Repr(PyValue_FromObjectBorrow(dct));
    Py_DECREF(dct);

    Py_ReprLeave(self);

    return repr;
}

static PyObject*
framelocalsproxy_or(PyObject *self, PyObject *other)
{
    if (!PyDict_Check(other) && !PyFrameLocalsProxy_Check(other)) {
        Py_RETURN_NOTIMPLEMENTED;
    }

    PyObject *result = PyDict_New();
    if (result == NULL) {
        return NULL;
    }

    if (PyDict_Update(result, self) < 0) {
        Py_DECREF(result);
        return NULL;
    }

    if (PyDict_Update(result, other) < 0) {
        Py_DECREF(result);
        return NULL;
    }

    return result;
}

static PyObject*
framelocalsproxy_inplace_or(PyObject *self, PyObject *other)
{
    if (!PyDict_Check(other) && !PyFrameLocalsProxy_Check(other)) {
        Py_RETURN_NOTIMPLEMENTED;
    }

    if (framelocalsproxy_merge(self, other) < 0) {
        Py_RETURN_NOTIMPLEMENTED;
    }

    return Py_NewRef(self);
}

static PyObject *
framelocalsproxy_values(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;
    PyCodeObject *co = _PyFrame_GetCode(frame->f_frame);
    PyObject *values = PyList_New(0);
    if (values == NULL) {
        return NULL;
    }
    PyObject *seen = PySet_New(NULL);
    if (seen == NULL) {
        Py_DECREF(values);
        return NULL;
    }

    for (int i = 0; i < co->co_nlocalsplus; i++) {
        PyObject *value = framelocalsproxy_getval(frame->f_frame, co, i);
        if (value == NULL && PyErr_Occurred()) {
            goto error;
        }
        if (value) {
            PyObject *name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
            int first = framelocalsproxy_is_first_occurrence(seen, name);
            if (first == 1) {
                if (_PyList_AppendValue((PyListObject *)values, PyValue_FromObjectBorrow(value)) < 0) {
                    Py_DECREF(value);
                    goto error;
                }
            }
            Py_DECREF(value);
            if (first < 0) {
                goto error;
            }
        }
    }
    Py_DECREF(seen);

    // Iterate through the extra locals
    if (frame->f_extra_locals) {
        Py_ssize_t j = 0;
        PyValue key = PyValue_NULL;
        PyValue value = PyValue_NULL;
        int rc;
        while ((rc = _PyDict_NextValue((PyDictObject *)frame->f_extra_locals, &j, &key, &value, NULL)) > 0) {
            int err = _PyList_AppendValue((PyListObject *)values, value);
            PyValue_CLOSE(key);
            PyValue_CLOSE(value);
            if (err < 0) {
                Py_DECREF(values);
                return NULL;
            }
        }
        if (rc < 0) {
            Py_DECREF(values);
            return NULL;
        }
    }

    return values;

error:
    Py_DECREF(seen);
    Py_DECREF(values);
    return NULL;
}

static PyObject *
framelocalsproxy_items(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;
    PyCodeObject *co = _PyFrame_GetCode(frame->f_frame);
    PyObject *items = PyList_New(0);
    if (items == NULL) {
        return NULL;
    }
    PyObject *seen = PySet_New(NULL);
    if (seen == NULL) {
        Py_DECREF(items);
        return NULL;
    }

    for (int i = 0; i < co->co_nlocalsplus; i++) {
        PyObject *name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
        PyObject *value = framelocalsproxy_getval(frame->f_frame, co, i);
        if (value == NULL && PyErr_Occurred()) {
            goto error;
        }

        if (value) {
            int first = framelocalsproxy_is_first_occurrence(seen, name);
            if (first == 1) {
                PyObject *pair = _PyTuple_FromPairTakeValue(PyValue_DUP(PyValue_FromObjectBorrow(name)), PyValue_PrepareOwned(value));
                if (pair == NULL) {
                    goto error;
                }
                if (_PyList_AppendTakeValue((PyListObject *)items, PyValue_PrepareOwned(pair)) < 0) {
                    goto error;
                }
            }
            else {
                Py_DECREF(value);
                if (first < 0) {
                    goto error;
                }
            }
        }
    }
    Py_DECREF(seen);
    seen = NULL;

    // Iterate through the extra locals
    if (frame->f_extra_locals) {
        Py_ssize_t j = 0;
        PyValue key = PyValue_NULL;
        PyValue value = PyValue_NULL;
        int rc;
        while ((rc = _PyDict_NextValue((PyDictObject *)frame->f_extra_locals, &j, &key, &value, NULL)) > 0) {
            PyObject *pair = _PyTuple_PackValues(2, (PyValueBorrow[]){PyValue_Borrow(key), PyValue_Borrow(value)});
            PyValue_CLOSE(key);
            PyValue_CLOSE(value);
            if (pair == NULL) {
                goto error;
            }

            if (_PyList_AppendTakeValue((PyListObject *)items, PyValue_PrepareOwned(pair)) < 0) {
                goto error;
            }
        }
        if (rc < 0) {
            goto error;
        }
    }

    return items;

error:
    Py_XDECREF(seen);
    Py_DECREF(items);
    return NULL;
}

static Py_ssize_t
framelocalsproxy_length(PyObject *self)
{
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;
    PyCodeObject *co = _PyFrame_GetCode(frame->f_frame);
    Py_ssize_t size = 0;

    if (frame->f_extra_locals != NULL) {
        assert(PyDict_Check(frame->f_extra_locals));
        size += PyDict_Size(frame->f_extra_locals);
    }

    PyObject *seen = PySet_New(NULL);
    if (seen == NULL) {
        return -1;
    }
    for (int i = 0; i < co->co_nlocalsplus; i++) {
        if (framelocalsproxy_hasval(frame->f_frame, co, i)) {
            PyObject *name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
            int first = framelocalsproxy_is_first_occurrence(seen, name);
            if (first < 0) {
                Py_DECREF(seen);
                return -1;
            }
            else if (first) {
                size++;
            }
        }
    }
    Py_DECREF(seen);
    return size;
}

static int
framelocalsproxy_contains(PyObject *self, PyObject *key)
{
    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;

    int i = framelocalsproxy_getkeyindex(frame, key, true, NULL);
    if (i == -2) {
        return -1;
    }
    if (i >= 0) {
        return 1;
    }

    /* As framelocalsproxy_getitem(): pin f_extra_locals for the lookup. */
    PyObject *extra = Py_XNewRef(frame->f_extra_locals);
    if (extra != NULL) {
        int found = _PyDict_ContainsValue((PyDictObject *)extra, PyValue_FromObjectBorrow(key));
        Py_DECREF(extra);
        return found;
    }

    return 0;
}

static PyObject* framelocalsproxy___contains__(PyObject *self, PyObject *key)
{
    int result = framelocalsproxy_contains(self, key);
    if (result < 0) {
        return NULL;
    }
    return PyBool_FromLong(result);
}

static PyObject*
framelocalsproxy_update(PyObject *self, PyObject *other)
{
    if (framelocalsproxy_merge(self, other) < 0) {
        PyErr_SetString(PyExc_TypeError, "update() argument must be dict or another FrameLocalsProxy");
        return NULL;
    }

    Py_RETURN_NONE;
}

static PyObject*
framelocalsproxy_get(PyObject* self, PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs < 1 || nargs > 2) {
        PyErr_SetString(PyExc_TypeError, "get expected 1 or 2 arguments");
        return NULL;
    }

    PyObject *key = args[0];
    PyObject *default_value = Py_None;

    if (nargs == 2) {
        default_value = args[1];
    }

    PyObject *result = framelocalsproxy_getitem(self, key);

    if (result == NULL) {
        if (PyErr_ExceptionMatches(PyExc_KeyError)) {
            PyErr_Clear();
            return Py_XNewRef(default_value);
        }
        return NULL;
    }

    return result;
}

static PyObject*
framelocalsproxy_setdefault(PyObject* self, PyObject *const *args, Py_ssize_t nargs)
{
    if (nargs < 1 || nargs > 2) {
        PyErr_SetString(PyExc_TypeError, "setdefault expected 1 or 2 arguments");
        return NULL;
    }

    PyObject *key = args[0];
    PyObject *default_value = Py_None;

    if (nargs == 2) {
        default_value = args[1];
    }

    PyObject *result = framelocalsproxy_getitem(self, key);

    if (result == NULL) {
        if (PyErr_ExceptionMatches(PyExc_KeyError)) {
            PyErr_Clear();
            if (framelocalsproxy_setitem(self, key, default_value) < 0) {
                return NULL;
            }
            return Py_XNewRef(default_value);
        }
        return NULL;
    }

    return result;
}

static PyObject*
framelocalsproxy_pop(PyObject* self, PyObject *const *args, Py_ssize_t nargs)
{
    if (!_PyArg_CheckPositional("pop", nargs, 1, 2)) {
        return NULL;
    }

    PyObject *key = args[0];
    PyObject *default_value = NULL;

    if (nargs == 2) {
        default_value = args[1];
    }

    PyFrameObject *frame = PyFrameLocalsProxyObject_CAST(self)->frame;

    int i = framelocalsproxy_getkeyindex(frame, key, false, NULL);
    if (i == -2) {
        return NULL;
    }

    if (i >= 0) {
        PyErr_SetString(PyExc_ValueError, "cannot remove local variables from FrameLocalsProxy");
        return NULL;
    }

    PyObject *result = NULL;

    if (frame->f_extra_locals == NULL) {
        if (default_value != NULL) {
            return Py_XNewRef(default_value);
        } else {
            _PyErr_SetKeyError(key);
            return NULL;
        }
    }

    PyValue popped;
    if (_PyDict_PopValue((PyDictObject *)frame->f_extra_locals, PyValue_FromObjectBorrow(key), &popped) < 0) {
        return NULL;
    }

    if (!PyValue_IsNull(popped)) {
        result = _PyValue_AsObjectAt(popped, BOX_SITE_DICT);
        PyValue_CLOSE(popped);
        if (result == NULL) {
            return NULL;
        }
    }

    if (result == NULL) {
        if (default_value != NULL) {
            return Py_XNewRef(default_value);
        } else {
            _PyErr_SetKeyError(key);
            return NULL;
        }
    }

    return result;
}

static PyObject*
framelocalsproxy_copy(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyObject* result = PyDict_New();

    if (result == NULL) {
        return NULL;
    }

    if (PyDict_Update(result, self) < 0) {
        Py_DECREF(result);
        return NULL;
    }

    return result;
}

static PyObject*
framelocalsproxy_reversed(PyObject *self, PyObject *Py_UNUSED(ignored))
{
    PyObject *result = framelocalsproxy_keys(self, NULL);

    if (result == NULL) {
        return NULL;
    }

    if (PyList_Reverse(result) < 0) {
        Py_DECREF(result);
        return NULL;
    }
    return result;
}

static PyNumberMethods framelocalsproxy_as_number = {
    .nb_or = framelocalsproxy_or,
    .nb_inplace_or = framelocalsproxy_inplace_or,
};

static PySequenceMethods framelocalsproxy_as_sequence = {
    .sq_contains = framelocalsproxy_contains,
};

static PyMappingMethods framelocalsproxy_as_mapping = {
    .mp_length = framelocalsproxy_length,
    .mp_subscript = framelocalsproxy_getitem,
    .mp_ass_subscript = framelocalsproxy_setitem,
};

static PyMethodDef framelocalsproxy_methods[] = {
    {"__contains__", framelocalsproxy___contains__, METH_O | METH_COEXIST, NULL},
    {"__getitem__", framelocalsproxy_getitem, METH_O | METH_COEXIST, NULL},
    {"update", framelocalsproxy_update, METH_O, NULL},
    {"__reversed__", framelocalsproxy_reversed, METH_NOARGS, NULL},
    {"copy", framelocalsproxy_copy, METH_NOARGS, NULL},
    {"keys", framelocalsproxy_keys, METH_NOARGS, NULL},
    {"values", framelocalsproxy_values, METH_NOARGS, NULL},
    {"items", _PyCFunction_CAST(framelocalsproxy_items), METH_NOARGS, NULL},
    {"get", _PyCFunction_CAST(framelocalsproxy_get), METH_FASTCALL, NULL},
    {"pop", _PyCFunction_CAST(framelocalsproxy_pop), METH_FASTCALL, NULL},
    {
        "setdefault",
        _PyCFunction_CAST(framelocalsproxy_setdefault),
        METH_FASTCALL,
        NULL
    },
    {NULL, NULL}   /* sentinel */
};

PyDoc_STRVAR(framelocalsproxy_doc,
"FrameLocalsProxy($frame)\n"
"--\n"
"\n"
"Create a write-through view of the locals dictionary for a frame.\n"
"\n"
"  frame\n"
"    the frame object to wrap.");

PyTypeObject PyFrameLocalsProxy_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    .tp_name = "FrameLocalsProxy",
    .tp_basicsize = sizeof(PyFrameLocalsProxyObject),
    .tp_dealloc = framelocalsproxy_dealloc,
    .tp_repr = &framelocalsproxy_repr,
    .tp_as_number = &framelocalsproxy_as_number,
    .tp_as_sequence = &framelocalsproxy_as_sequence,
    .tp_as_mapping = &framelocalsproxy_as_mapping,
    .tp_getattro = PyObject_GenericGetAttr,
    .tp_setattro = PyObject_GenericSetAttr,
    .tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC | Py_TPFLAGS_MAPPING,
    .tp_traverse = framelocalsproxy_visit,
    .tp_clear = framelocalsproxy_tp_clear,
    .tp_richcompare = framelocalsproxy_richcompare,
    .tp_iter = framelocalsproxy_iter,
    .tp_methods = framelocalsproxy_methods,
    .tp_alloc = PyType_GenericAlloc,
    .tp_new = framelocalsproxy_new,
    .tp_free = PyObject_GC_Del,
    .tp_doc = framelocalsproxy_doc,
};

PyObject *
_PyFrameLocalsProxy_New(PyFrameObject *frame)
{
    PyObject* args = _PyTuple_PackValues(1, (PyValueBorrow[]){_PyValue_FromObjectKnown(_PyObject_CAST(frame))});
    if (args == NULL) {
        return NULL;
    }

    PyObject* proxy = framelocalsproxy_new(&PyFrameLocalsProxy_Type, args, NULL);
    Py_DECREF(args);
    return proxy;
}

static PyMemberDef frame_memberlist[] = {
    {"f_trace_lines",   Py_T_BOOL,         OFF(f_trace_lines), 0},
    {NULL}      /* Sentinel */
};

/*[clinic input]
@critical_section
@getter
frame.f_locals as frame_locals

Return the mapping used by the frame to look up local variables.
[clinic start generated code]*/

static PyObject *
frame_locals_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=b4ace8bb4cae71f4 input=7bd444d0dc8ddf44]*/
{
    assert(!_PyFrame_IsIncomplete(self->f_frame));

    PyCodeObject *co = _PyFrame_GetCode(self->f_frame);

    if (!(co->co_flags & CO_OPTIMIZED) && !_PyFrame_HasHiddenLocals(self->f_frame)) {
        if (self->f_locals == NULL) {
            // We found cases when f_locals is NULL for non-optimized code.
            // We fill the f_locals with an empty dict to avoid crash until
            // we find the root cause.
            self->f_locals = PyDict_New();
            if (self->f_locals == NULL) {
                return NULL;
            }
            if (!_PyObject_GC_IS_TRACKED((PyObject *)self)) {
                _PyObject_GC_TRACK((PyObject *)self);
            }
        }
        return Py_NewRef(self->f_locals);
    }

    return _PyFrameLocalsProxy_New(self);
}

int
PyFrame_GetLineNumber(PyFrameObject *f)
{
    assert(f != NULL);
    if (f->f_lineno == -1) {
        // We should calculate it once. If we can't get the line number,
        // set f->f_lineno to 0.
        f->f_lineno = PyUnstable_InterpreterFrame_GetLine(f->f_frame);
        if (f->f_lineno < 0) {
            f->f_lineno = 0;
            return -1;
        }
    }

    if (f->f_lineno > 0) {
        return f->f_lineno;
    }
    return PyUnstable_InterpreterFrame_GetLine(f->f_frame);
}

/*[clinic input]
@critical_section
@getter
frame.f_lineno as frame_lineno

Return the current line number in the frame.
[clinic start generated code]*/

static PyObject *
frame_lineno_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=70f35de5ac7ad630 input=87b9ec648b742936]*/
{
    int lineno = PyFrame_GetLineNumber(self);
    if (lineno < 0) {
        Py_RETURN_NONE;
    }
    return PyLong_FromLong(lineno);
}

/*[clinic input]
@critical_section
@getter
frame.f_lasti as frame_lasti

Return the index of the last attempted instruction in the frame.
[clinic start generated code]*/

static PyObject *
frame_lasti_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=03275b4f0327d1a2 input=0225ed49cb1fbeeb]*/
{
    if (self->f_source_event >= 0) {
        // A line event of an operation that has no word: the instruction
        // that the stack bytecode has for it
        PyCodeObject *code = _PyFrame_GetCode(self->f_frame);
        _PyIRObservationMap source = _PyIRObservation_Stored(code);
        _PyIRObservationEvent event;
        _PyIRObservation_Event(&source, (uint32_t)self->f_source_event, &event);
        if (event.offset >= 0) {
            return PyLong_FromLong(event.offset * (int)sizeof(_Py_CODEUNIT));
        }
    }
    int lasti = PyUnstable_InterpreterFrame_GetLasti(self->f_frame);
    if (lasti < 0) {
        return PyLong_FromLong(-1);
    }
    return PyLong_FromLong(lasti);
}

/*[clinic input]
@critical_section
@getter
frame.f_globals as frame_globals

Return the global variables in the frame.
[clinic start generated code]*/

static PyObject *
frame_globals_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=7758788c32885528 input=7fff7241357d314d]*/
{
    PyObject *globals = _PyFrame_GetGlobals(self->f_frame);
    if (globals == NULL) {
        globals = Py_None;
    }
    return Py_NewRef(globals);
}

/*[clinic input]
@critical_section
@getter
frame.f_builtins as frame_builtins

Return the built-in variables in the frame.
[clinic start generated code]*/

static PyObject *
frame_builtins_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=45362faa6d42c702 input=27c696d6ffcad2c7]*/
{
    if (self->f_frame->f_funcobj == NULL) {
        Py_RETURN_NONE;
    }
    return Py_NewRef(_PyFrame_GetBuiltins(self->f_frame));
}

/* f_code is a value getter, so that LOAD_ATTR_GETSET reads it without boxing
   the frame or the result. */
static PyValue
frame_code_value(PyValueBorrow self, void *closure)
{
    PyFrameObject *frame = (PyFrameObject *)PyValue_AsKnownObjectBorrow(self);
    if (PySys_Audit("object.__getattr__", "Os", frame, "f_code") < 0) {
        return PyValue_NULL;
    }
    return PyValue_FromObjectSteal((PyObject *)PyFrame_GetCode(frame));
}

/*[clinic input]
@critical_section
@getter
frame.f_back as frame_back
[clinic start generated code]*/

static PyObject *
frame_back_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=3a84c22a55a63c79 input=9e528570d0e1f44a]*/
{
    PyObject *res = (PyObject *)PyFrame_GetBack(self);
    if (res == NULL && !PyErr_Occurred()) {
        Py_RETURN_NONE;
    }
    return res;
}

/*[clinic input]
@critical_section
@getter
frame.f_trace_opcodes as frame_trace_opcodes

Return True if opcode tracing is enabled, False otherwise.
[clinic start generated code]*/

static PyObject *
frame_trace_opcodes_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=53ff41d09cc32e87 input=4eb91dc88e04677a]*/
{
    return self->f_trace_opcodes ? Py_True : Py_False;
}

/*[clinic input]
@critical_section
@setter
frame.f_trace_opcodes as frame_trace_opcodes
[clinic start generated code]*/

static int
frame_trace_opcodes_set_impl(PyFrameObject *self, PyObject *value)
/*[clinic end generated code: output=92619da2bfccd449 input=7e286eea3c0333ff]*/
{
    if (!PyBool_Check(value)) {
        PyErr_SetString(PyExc_TypeError,
                        "attribute value type must be bool");
        return -1;
    }
    if (value == Py_True) {
        self->f_trace_opcodes = 1;
        if (self->f_trace) {
            return _PyEval_SetOpcodeTrace(self, true);
        }
    }
    else {
        self->f_trace_opcodes = 0;
        return _PyEval_SetOpcodeTrace(self, false);
    }
    return 0;
}

static int *
marklines(PyCodeObject *code, int len)
{
    PyCodeAddressRange bounds;
    _PyCode_InitAddressRange(code, &bounds);
    assert (bounds.ar_end == 0);
    int last_line = -1;

    int *linestarts = PyMem_New(int, len);
    if (linestarts == NULL) {
        return NULL;
    }
    for (int i = 0; i < len; i++) {
        linestarts[i] = -1;
    }

    // The line table counts the code units of co_code; a line starts at the
    // first word of its first instruction that has one
    while (_PyLineTable_NextAddressRange(&bounds)) {
        if (bounds.ar_line != last_line && bounds.ar_line != -1) {
            int word = _PyCode_OffsetWord(code, bounds.ar_start);
            if (word < len) {
                linestarts[word] = bounds.ar_line;
            }
            last_line = bounds.ar_line;
        }
    }
    return linestarts;
}

static int
first_line_not_before(int *lines, int len, int line)
{
    int result = INT_MAX;
    for (int i = 0; i < len; i++) {
        if (lines[i] < result && lines[i] >= line) {
            result = lines[i];
        }
    }
    if (result == INT_MAX) {
        return -1;
    }
    return result;
}

static bool frame_is_suspended(PyFrameObject *frame)
{
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    if (frame->f_frame->owner == FRAME_OWNED_BY_GENERATOR) {
        PyGenObject *gen = _PyGen_GetGeneratorFromFrame(frame->f_frame);
        return FRAME_STATE_SUSPENDED(gen->gi_frame_state);
    }
    return false;
}

/* Model CPython's evaluation stack over co_code (matching upstream
 * frameobject.c) so multi-site lines (such as a `for` header vs its `END_FOR`
 * exit) prefer the exact target upstream selects, before _PyFrameJump_Plan
 * proves register-IR ownership. */
typedef enum {
    FRAME_BC_ITERATOR = 1,
    FRAME_BC_EXCEPT = 2,
    FRAME_BC_OBJECT = 3,
    FRAME_BC_NULL = 4,
    FRAME_BC_LASTI = 5,
} FrameBcKind;

#define FRAME_BC_BITS 3
#define FRAME_BC_MASK ((1LL << FRAME_BC_BITS) - 1)
#define FRAME_BC_UNINITIALIZED (-2LL)
#define FRAME_BC_OVERFLOWED (-1LL)
#define FRAME_BC_EMPTY 0LL
#define FRAME_BC_MAX_ENTRIES (63 / FRAME_BC_BITS)
#define FRAME_BC_WILL_OVERFLOW (1ULL << ((FRAME_BC_MAX_ENTRIES - 1) * FRAME_BC_BITS))

static inline int64_t
frame_bc_push(int64_t stack, FrameBcKind kind)
{
    if ((uint64_t)stack >= FRAME_BC_WILL_OVERFLOW) {
        return FRAME_BC_OVERFLOWED;
    }
    return (stack << FRAME_BC_BITS) | kind;
}

static inline int64_t
frame_bc_pop(int64_t stack)
{
    return Py_ARITHMETIC_RIGHT_SHIFT(int64_t, stack, FRAME_BC_BITS);
}

static inline FrameBcKind
frame_bc_top(int64_t stack)
{
    return (FrameBcKind)(stack & FRAME_BC_MASK);
}

static inline FrameBcKind
frame_bc_peek(int64_t stack, int n)
{
    assert(n >= 1);
    return (FrameBcKind)((stack >> (FRAME_BC_BITS * (n - 1))) & FRAME_BC_MASK);
}

static int64_t
frame_bc_swap(int64_t stack, int n)
{
    assert(n >= 1);
    FrameBcKind to_swap = frame_bc_peek(stack, n);
    FrameBcKind top = frame_bc_top(stack);
    int shift = FRAME_BC_BITS * (n - 1);
    int64_t replaced_low = (stack & ~(FRAME_BC_MASK << shift)) |
                           ((int64_t)top << shift);
    return (replaced_low & ~FRAME_BC_MASK) | to_swap;
}

static int64_t
frame_bc_pop_to_level(int64_t stack, int level)
{
    if (level == 0) {
        return FRAME_BC_EMPTY;
    }
    int64_t level_max = FRAME_BC_MASK << ((level - 1) * FRAME_BC_BITS);
    while (stack > level_max) {
        stack = frame_bc_pop(stack);
    }
    return stack;
}

static int
frame_bc_compatible_kind(FrameBcKind from, FrameBcKind to)
{
    if (to == 0) {
        return 0;
    }
    if (to == FRAME_BC_OBJECT) {
        return from != FRAME_BC_NULL;
    }
    if (to == FRAME_BC_NULL) {
        return 1;
    }
    return from == to;
}

static int
frame_bc_compatible_stack(int64_t from_stack, int64_t to_stack)
{
    if (from_stack < 0 || to_stack < 0) {
        return 0;
    }
    while (from_stack > to_stack) {
        from_stack = frame_bc_pop(from_stack);
    }
    while (from_stack) {
        if (!frame_bc_compatible_kind(frame_bc_top(from_stack),
                                      frame_bc_top(to_stack)))
        {
            return 0;
        }
        from_stack = frame_bc_pop(from_stack);
        to_stack = frame_bc_pop(to_stack);
    }
    return to_stack == 0;
}

static int
frame_preferred_bytecode_target(PyCodeObject *code, int current, int bc_cur,
                                bool has_source_event, int new_lineno,
                                bool *bc_analyzed)
{
    *bc_analyzed = false;
    int bc_len = (int)Py_SIZE(code);
    if (bc_len <= 0 || bc_cur < 0 || bc_cur >= bc_len) {
        return -1;
    }
    int *bc_lines = PyMem_New(int, bc_len);
    int64_t *stacks = PyMem_New(int64_t, bc_len + 1);
    int *prev_inst = PyMem_New(int, bc_len);
    unsigned char *is_target = PyMem_Calloc((size_t)bc_len, 1);
    if (bc_lines == NULL || stacks == NULL || prev_inst == NULL || is_target == NULL) {
        PyMem_Free(bc_lines);
        PyMem_Free(stacks);
        PyMem_Free(prev_inst);
        PyMem_Free(is_target);
        return -1;
    }
    for (int i = 0; i < bc_len; i++) {
        bc_lines[i] = -1;
        prev_inst[i] = -1;
    }
    PyCodeAddressRange bounds;
    _PyCode_InitAddressRange(code, &bounds);
    int last_line = -1;
    while (_PyLineTable_NextAddressRange(&bounds)) {
        int start_u = bounds.ar_start / (int)sizeof(_Py_CODEUNIT);
        if (start_u < bc_len && bounds.ar_line != last_line && bounds.ar_line != -1) {
            bc_lines[start_u] = bounds.ar_line;
            last_line = bounds.ar_line;
        }
    }
    const _Py_CODEUNIT *units = _PyCode_CODE(code);
    bool valid = true;
    int last_inst = -1;
    for (int i = 0; i < bc_len; ) {
        int inst_start = i;
        prev_inst[inst_start] = last_inst;
        last_inst = inst_start;
        _Py_CODEUNIT inst = units[i];
        int opcode = _PyOpcode_Deopt[inst.op.code];
        int oparg = 0;
        while (opcode == EXTENDED_ARG && i + 1 < bc_len) {
            oparg = (oparg << 8) | inst.op.arg;
            i++;
            inst = units[i];
            opcode = _PyOpcode_Deopt[inst.op.code];
        }
        oparg = (oparg << 8) | inst.op.arg;
        int next_i = i + _PyOpcode_Caches[opcode] + 1;
        if (next_i > bc_len) {
            valid = false;
            break;
        }
        switch (opcode) {
            case POP_JUMP_IF_FALSE:
            case POP_JUMP_IF_TRUE:
            case POP_JUMP_IF_NONE:
            case POP_JUMP_IF_NOT_NONE:
            case SEND:
            case JUMP_FORWARD:
            case FOR_ITER:
            {
                int j = next_i + oparg;
                if (j >= 0 && j < bc_len) {
                    is_target[j] = 1;
                }
                break;
            }
            case JUMP_BACKWARD:
            case JUMP_BACKWARD_NO_INTERRUPT:
            {
                int j = next_i - oparg;
                if (j >= 0 && j < bc_len) {
                    is_target[j] = 1;
                }
                break;
            }
            default:
                break;
        }
        i = next_i;
    }
    for (int i = 1; i <= bc_len; i++) {
        stacks[i] = FRAME_BC_UNINITIALIZED;
    }
    stacks[0] = FRAME_BC_EMPTY;
    int todo = 1;
    while (todo && valid) {
        todo = 0;
        for (int i = 0; i < bc_len && valid; ) {
            int64_t next_stack = stacks[i];
            _Py_CODEUNIT inst = units[i];
            int opcode = _PyOpcode_Deopt[inst.op.code];
            int oparg = 0;
            while (opcode == EXTENDED_ARG && i + 1 < bc_len) {
                oparg = (oparg << 8) | inst.op.arg;
                i++;
                inst = units[i];
                opcode = _PyOpcode_Deopt[inst.op.code];
                stacks[i] = next_stack;
            }
            oparg = (oparg << 8) | inst.op.arg;
            int next_i = i + _PyOpcode_Caches[opcode] + 1;
            if (next_i > bc_len) {
                valid = false;
                break;
            }
            if (next_stack == FRAME_BC_UNINITIALIZED) {
                i = next_i;
                continue;
            }
            switch (opcode) {
                case POP_JUMP_IF_FALSE:
                case POP_JUMP_IF_TRUE:
                case POP_JUMP_IF_NONE:
                case POP_JUMP_IF_NOT_NONE:
                {
                    int j = next_i + oparg;
                    if (j < 0 || j >= bc_len) {
                        valid = false;
                        break;
                    }
                    next_stack = frame_bc_pop(next_stack);
                    stacks[j] = next_stack;
                    stacks[next_i] = next_stack;
                    break;
                }
                case SEND:
                {
                    int j = next_i + oparg;
                    if (j < 0 || j >= bc_len) {
                        valid = false;
                        break;
                    }
                    stacks[j] = next_stack;
                    stacks[next_i] = next_stack;
                    break;
                }
                case JUMP_FORWARD:
                {
                    int j = next_i + oparg;
                    if (j < 0 || j >= bc_len) {
                        valid = false;
                        break;
                    }
                    stacks[j] = next_stack;
                    break;
                }
                case JUMP_BACKWARD:
                case JUMP_BACKWARD_NO_INTERRUPT:
                {
                    int j = next_i - oparg;
                    if (j < 0 || j >= bc_len) {
                        valid = false;
                        break;
                    }
                    if (stacks[j] == FRAME_BC_UNINITIALIZED && j < i) {
                        todo = 1;
                    }
                    stacks[j] = next_stack;
                    break;
                }
                case GET_ITER:
                    next_stack = frame_bc_push(frame_bc_pop(next_stack), FRAME_BC_ITERATOR);
                    next_stack = frame_bc_push(next_stack, FRAME_BC_ITERATOR);
                    stacks[next_i] = next_stack;
                    break;
                case GET_AITER:
                    next_stack = frame_bc_push(frame_bc_pop(next_stack), FRAME_BC_ITERATOR);
                    stacks[next_i] = next_stack;
                    break;
                case FOR_ITER:
                {
                    int64_t target_stack = frame_bc_push(next_stack, FRAME_BC_OBJECT);
                    int j = next_i + oparg;
                    if (j < 0 || j >= bc_len) {
                        valid = false;
                        break;
                    }
                    stacks[next_i] = target_stack;
                    stacks[j] = target_stack;
                    break;
                }
                case END_ASYNC_FOR:
                    next_stack = frame_bc_pop(frame_bc_pop(next_stack));
                    stacks[next_i] = next_stack;
                    break;
                case PUSH_EXC_INFO:
                    next_stack = frame_bc_push(next_stack, FRAME_BC_EXCEPT);
                    stacks[next_i] = next_stack;
                    break;
                case POP_EXCEPT:
                    next_stack = frame_bc_pop(next_stack);
                    stacks[next_i] = next_stack;
                    break;
                case RETURN_VALUE:
                case RAISE_VARARGS:
                case RERAISE:
                    break;
                case PUSH_NULL:
                    next_stack = frame_bc_push(next_stack, FRAME_BC_NULL);
                    stacks[next_i] = next_stack;
                    break;
                case LOAD_GLOBAL:
                    next_stack = frame_bc_push(next_stack, FRAME_BC_OBJECT);
                    if (oparg & 1) {
                        next_stack = frame_bc_push(next_stack, FRAME_BC_NULL);
                    }
                    stacks[next_i] = next_stack;
                    break;
                case LOAD_ATTR:
                    if (oparg & 1) {
                        next_stack = frame_bc_pop(next_stack);
                        next_stack = frame_bc_push(next_stack, FRAME_BC_OBJECT);
                        next_stack = frame_bc_push(next_stack, FRAME_BC_NULL);
                    }
                    stacks[next_i] = next_stack;
                    break;
                case SWAP:
                    if (oparg < 1 || oparg > FRAME_BC_MAX_ENTRIES) {
                        next_stack = FRAME_BC_OVERFLOWED;
                    }
                    else {
                        next_stack = frame_bc_swap(next_stack, oparg);
                    }
                    stacks[next_i] = next_stack;
                    break;
                case COPY:
                    if (oparg < 1 || oparg > FRAME_BC_MAX_ENTRIES) {
                        next_stack = FRAME_BC_OVERFLOWED;
                    }
                    else {
                        next_stack = frame_bc_push(next_stack, frame_bc_peek(next_stack, oparg));
                    }
                    stacks[next_i] = next_stack;
                    break;
                default:
                {
                    int delta = PyCompile_OpcodeStackEffect(opcode, oparg);
                    if (delta == PY_INVALID_STACK_EFFECT) {
                        valid = false;
                        break;
                    }
                    while (delta < 0) {
                        next_stack = frame_bc_pop(next_stack);
                        delta++;
                    }
                    while (delta > 0) {
                        next_stack = frame_bc_push(next_stack, FRAME_BC_OBJECT);
                        delta--;
                    }
                    stacks[next_i] = next_stack;
                    break;
                }
            }
            i = next_i;
        }
        unsigned char *scan = (unsigned char *)PyBytes_AS_STRING(code->co_exceptiontable);
        unsigned char *end = scan + PyBytes_GET_SIZE(code->co_exceptiontable);
        while (valid && scan < end) {
            int start_offset, size, handler, depth_and_lasti;
            scan = parse_varint(scan, &start_offset);
            scan = parse_varint(scan, &size);
            scan = parse_varint(scan, &handler);
            scan = parse_varint(scan, &depth_and_lasti);
            if (start_offset < 0 || start_offset >= bc_len ||
                handler < 0 || handler >= bc_len)
            {
                valid = false;
                break;
            }
            is_target[handler] = 1;
            int level = depth_and_lasti >> 1;
            int lasti = depth_and_lasti & 1;
            if (stacks[start_offset] != FRAME_BC_UNINITIALIZED &&
                stacks[handler] == FRAME_BC_UNINITIALIZED)
            {
                todo = 1;
                int64_t target_stack = frame_bc_pop_to_level(stacks[start_offset], level);
                if (lasti) {
                    target_stack = frame_bc_push(target_stack, FRAME_BC_LASTI);
                }
                target_stack = frame_bc_push(target_stack, FRAME_BC_EXCEPT);
                stacks[handler] = target_stack;
            }
        }
    }
    int best_word = -1;
    /* Register-IR lowering may elide leading loads on a line (e.g.
     * LOAD_FAST_BORROW before LOAD_ATTR), leaving bc_cur inside the line at a
     * deeper stack than the statement's line start.  Walk back ONLY across
     * elided bytecode instructions that map to the same IR word `current` and
     * do not cross a control-flow join (e.g. FOR_ITER backedge target). */
    if (!has_source_event) {
        while (bc_cur > 0 && bc_lines[bc_cur] < 0 && !is_target[bc_cur]) {
            int prev = prev_inst[bc_cur];
            if (prev < 0 ||
                _PyCode_OffsetWord(code, prev * (int)sizeof(_Py_CODEUNIT)) != current)
            {
                break;
            }
            bc_cur = prev;
        }
    }
    if (valid && stacks[bc_cur] >= 0) {
        *bc_analyzed = true;
        int64_t best_stack = FRAME_BC_OVERFLOWED;
        int bc_best = -1;
        int64_t start_stack = stacks[bc_cur];
        for (int i = 0; i < bc_len; i++) {
            if (bc_lines[i] == new_lineno &&
                frame_bc_compatible_stack(start_stack, stacks[i]) &&
                stacks[i] > best_stack)
            {
                best_stack = stacks[i];
                bc_best = i;
            }
        }
        if (bc_best >= 0) {
            int bc_target = bc_best;
            if (_PyOpcode_Deopt[units[bc_target].op.code] == END_FOR) {
                bc_target++;
                if (bc_target < bc_len &&
                    _PyOpcode_Deopt[units[bc_target].op.code] == POP_ITER)
                {
                    bc_target++;
                }
            }
            if (bc_target < bc_len) {
                best_word = _PyCode_OffsetWord(
                    code, bc_target * (int)sizeof(_Py_CODEUNIT));
            }
        }
    }
    PyMem_Free(bc_lines);
    PyMem_Free(stacks);
    PyMem_Free(prev_inst);
    PyMem_Free(is_target);
    return best_word;
}

/* A debugger transfer is a cold transaction over an observed register phase.
 * Prove the target's incoming owners and semantic protocol roots before
 * changing any home: a line number cannot create an iterator, handled
 * exception or saved outer-local binding. A cancellable pre-operation phase
 * may retire expression inputs that the selected target does not need.
 * Detach surplus owners, commit the continuation, then run closing callbacks.
 */
/*[clinic input]
@critical_section
@setter
frame.f_lineno as frame_lineno
[clinic start generated code]*/

static int
frame_lineno_set_impl(PyFrameObject *self, PyObject *value)
/*[clinic end generated code: output=e64c86ff6be64292 input=36ed3c896b27fb91]*/
{
    PyCodeObject *code = _PyFrame_GetCode(self->f_frame);
    /* f_lineno must be an integer. */
    if (!PyLong_CheckExact(value)) {
        PyErr_SetString(PyExc_ValueError,
                        "lineno must be an integer");
        return -1;
    }

    bool is_suspended = frame_is_suspended(self);
    /* Event eligibility permits a request; the phase and owner proofs below
     * still decide whether this particular transfer can be performed. */
    int what_event = PyThreadState_GET()->what_event;
    if (what_event < 0) {
        PyErr_Format(PyExc_ValueError,
                    "f_lineno can only be set in a trace function");
        return -1;
    }
    _PyThreadStateImpl *line_tstate = (_PyThreadStateImpl *)PyThreadState_GET();
    _PyInterpreterFrame *observed = line_tstate->observed_frame;
    /* A running frame that is not the innermost observed frame of this
     * thread has a call in flight, or runs on another thread: its callee is
     * running or has not yet returned to it.  As upstream, the jump is
     * refused; a waiting caller's continuation changes only through the
     * monitoring walk.  This refusal comes before the switch is resolved
     * below. */
    if (!is_suspended && observed != self->f_frame) {
        PyErr_SetString(PyExc_ValueError, "can't jump during a call");
        return -1;
    }
    switch (what_event) {
        case PY_MONITORING_EVENT_PY_RESUME:
        case PY_MONITORING_EVENT_JUMP:
        case PY_MONITORING_EVENT_BRANCH:
        case PY_MONITORING_EVENT_BRANCH_LEFT:
        case PY_MONITORING_EVENT_BRANCH_RIGHT:
        case PY_MONITORING_EVENT_LINE:
        case PY_MONITORING_EVENT_PY_YIELD:
            /* Setting f_lineno is allowed for the above events */
            break;
        case PY_MONITORING_EVENT_PY_START:
            PyErr_Format(PyExc_ValueError,
                     "can't jump from the 'call' trace event of a new frame");
            return -1;
        case PY_MONITORING_EVENT_CALL:
        case PY_MONITORING_EVENT_C_RETURN:
            PyErr_SetString(PyExc_ValueError,
                "can't jump during a call");
            return -1;
        case PY_MONITORING_EVENT_PY_RETURN:
        case PY_MONITORING_EVENT_PY_UNWIND:
        case PY_MONITORING_EVENT_PY_THROW:
        case PY_MONITORING_EVENT_RAISE:
        case PY_MONITORING_EVENT_C_RAISE:
        case PY_MONITORING_EVENT_INSTRUCTION:
        case PY_MONITORING_EVENT_EXCEPTION_HANDLED:
            PyErr_Format(PyExc_ValueError,
                "can only jump from a 'line' trace event");
            return -1;
        default:
            PyErr_SetString(PyExc_SystemError,
                "unexpected event type");
            return -1;
    }

    int new_lineno;

    /* Fail if the line falls outside the code block and
        select first line with actual code. */
    int overflow;
    long l_new_lineno = _PyValue_AsLongAndOverflow(PyValue_FromObjectBorrow(value), &overflow);
    if (overflow
#if SIZEOF_LONG > SIZEOF_INT
        || l_new_lineno > INT_MAX
        || l_new_lineno < INT_MIN
#endif
    ) {
        PyErr_SetString(PyExc_ValueError,
                        "lineno out of range");
        return -1;
    }
    new_lineno = (int)l_new_lineno;

    if (new_lineno < code->co_firstlineno) {
        PyErr_Format(PyExc_ValueError,
                    "line %d comes before the current code block",
                    new_lineno);
        return -1;
    }

    /* PyCode_NewWithPosOnlyArgs limits co_code to be under INT_MAX so this
     * should never overflow. */
    int len = (int)_PyCode_IRSize(code);
    int *lines = marklines(code, len);
    if (lines == NULL) {
        return -1;
    }

    int requested_line = new_lineno;
    new_lineno = first_line_not_before(lines, len, requested_line);
    _PyIRObservationMap source = _PyIRObservation_Stored(code);
    for (uint32_t j = 0; j < source.nrecords; j++) {
        _PyIRObservationEvent event;
        _PyIRObservation_Event(&source, j, &event);
        if (event.line >= 0 && event.line >= requested_line &&
            (new_lineno < 0 || event.line < new_lineno))
        {
            new_lineno = event.line;
        }
    }
    if (new_lineno < 0) {
        PyErr_Format(PyExc_ValueError,
                    "line %d comes after the current code block",
                    (int)l_new_lineno);
        PyMem_Free(lines);
        return -1;
    }

    /* The thread-and-frame refusals come before this point; later refusals
     * may still follow.  The jump reads and writes the frame's resume point,
     * which a monitoring change may have sent to the switch word of this
     * thread, so it is resolved first.  A later refusal leaves it resolved,
     * which is harmless: resolving sets the loop-switch bit, so the frame
     * switches at its next poll. */
    if (!is_suspended) {
        _PyEval_SwitchResolve((PyThreadState *)line_tstate, self->f_frame);
    }

    bool warned_already = false;
    int forced_target = -1;
    /* Repeating the actual real-LINE phase needs no reconstruction, even
     * inside a protected region. Source-only callbacks publish a predecessor
     * and can carry another EH recipe, so logical offset equality is not this
     * proof. Keep every owner and the handled-exception link unchanged. */
    _PyInterpreterFrame *frame_at_line = self->f_frame;
    int real_current = _PyFrame_InstrOffset(frame_at_line, frame_at_line->instr_ptr);
    _PyFrameJumpStoppedState identity_phase = _PyFrameJump_StoppedState(
        self, real_current, what_event, observed);
    if (!is_suspended && self->f_source_event < 0 &&
        identity_phase.kind == _PY_FRAME_JUMP_PRE_WORD &&
        PyCode_Addr2Line(code, _PyCode_WordOffset(code, real_current)) == new_lineno)
    {
        if (self->f_lineno_generation == UINT64_MAX) {
            PyMem_Free(lines);
            PyErr_SetString(PyExc_OverflowError, "debugger redirect generation exhausted");
            return -1;
        }
        int unbound = 0;
        for (int i = 0; i < code->co_nlocalsplus; i++) {
            unbound += PyValue_IsNull(frame_at_line->slots[i]);
        }
        bool redirected_in_warning = false;
        if (unbound) {
            _PyInstr *before_pc = frame_at_line->instr_ptr;
            _PyInstr *before_return = frame_at_line->return_pc;
            int before_event = self->f_source_event;
            uint64_t before_generation = self->f_lineno_generation;
            const char *e = "assigning None to %d unbound local%s";
            const char *s = (unbound == 1) ? "" : "s";
            if (PyErr_WarnFormat(PyExc_RuntimeWarning, 0, e, unbound, s)) {
                PyMem_Free(lines);
                return -1;
            }
            if (self->f_frame != frame_at_line) {
                PyMem_Free(lines);
                return 0;
            }
            redirected_in_warning =
                frame_at_line->instr_ptr != before_pc ||
                frame_at_line->return_pc != before_return ||
                self->f_source_event != before_event ||
                self->f_lineno_generation != before_generation;
            if (!redirected_in_warning) {
                for (int i = 0; i < code->co_nlocalsplus; i++) {
                    if (PyValue_IsNull(frame_at_line->slots[i])) {
                        frame_at_line->slots[i] = PyValue_None;
                    }
                }
            }
        }
        if (!redirected_in_warning) {
            PyMem_Free(lines);
            frame_at_line->return_pc = frame_at_line->instr_ptr;
            self->f_line_next = -1;
            self->f_lineno = 0;
            self->f_lineno_generation++;
            _PyEval_InvalidateSourceErrors(PyThreadState_GET(), frame_at_line);
            return 0;
        }
        /* Match upstream CPython: when a warning hook redirects this same
         * frame, the outer assignment still commits its target after the
         * hook returns, re-proving owners from the frame's new position. */
        warned_already = true;
        forced_target = real_current;
    }

    /* Protected and suspended resumptions need explicit owner/exception
     * recipes. Do not let a frontend stack projection authorize them. */
    if (is_suspended || what_event == PY_MONITORING_EVENT_PY_YIELD) {
        PyMem_Free(lines);
        PyErr_SetString(PyExc_ValueError,
                        "jump requires a suspended or protected owner recipe");
        return -1;
    }
    _PyFrameJumpAnalysis analysis = {0};
    _PyFrameJumpPlan plan = {0};
    int current = _PyFrame_InstrOffset(self->f_frame, self->f_frame->instr_ptr);
    assert(observed == self->f_frame);
    if (self->f_source_event >= 0) {
        _PyIRObservationEvent event;
        _PyIRObservation_Event(&source, (uint32_t)self->f_source_event, &event);
        current = event.to;
    }
    _PyFrameJumpStoppedState phase = _PyFrameJump_StoppedState(self, current, what_event,
                                                       observed);
    if (_PyFrameJump_Analyze(self->f_frame,
                              phase.kind == _PY_FRAME_JUMP_PRE_WORD, &analysis) < 0) {
        PyMem_Free(lines);
        return -1;
    }
    int bound = _PyFrameJump_BindStoppedState(self, &analysis, &phase);
    if (bound <= 0) {
        _PyFrameJump_AnalysisClear(&analysis);
        PyMem_Free(lines);
        if (bound == 0) {
            PyErr_SetString(PyExc_ValueError,
                            "jump requires an incoming temporary register owner");
        }
        return -1;
    }
    plan.stride = analysis.stride;
    plan.preserve = PyMem_Calloc(plan.stride, sizeof(uint64_t));
    /* Reserve restore slots for saved locals, temp relocations, and exiting
     * an active except block. */
    plan.restores = PyMem_Calloc((size_t)analysis.nsave_columns +
                                 (size_t)analysis.nt + 1,
                                 sizeof(*plan.restores));
    if (plan.preserve == NULL || plan.restores == NULL) {
        _PyFrameJump_PlanClear(&plan);
        _PyFrameJump_AnalysisClear(&analysis);
        PyMem_Free(lines);
        PyErr_NoMemory();
        return -1;
    }
    /* A source callback observes a post-operation edge. Require its actual
     * context to agree with the selected landing's derived context; merging
     * at event.to alone cannot establish the stopped phase. */
    if (self->f_source_event >= 0) {
        _PyIRObservationEvent event;
        _PyIRObservation_Event(&source, (uint32_t)self->f_source_event, &event);
        int *origins = PyMem_New(int, Py_MAX(analysis.nt, 1));
        if (origins == NULL) {
            _PyFrameJump_AnalysisClear(&analysis);
            _PyFrameJump_PlanClear(&plan); PyMem_Free(lines);
            PyErr_NoMemory();
            return -1;
        }
        memcpy(origins, analysis.origins + (size_t)event.from * analysis.nt,
               (size_t)analysis.nt * sizeof(int));
        int *saved = PyMem_New(int, Py_MAX(analysis.nsave_columns, 1));
        if (saved == NULL) {
            PyMem_Free(origins); _PyFrameJump_AnalysisClear(&analysis);
            _PyFrameJump_PlanClear(&plan); PyMem_Free(lines);
            PyErr_NoMemory();
            return -1;
        }
        memcpy(saved, analysis.save_tops + (size_t)event.from * analysis.nsave_columns,
               (size_t)analysis.nsave_columns * sizeof(int));
        int context = _PyFrameJump_ContextNormal(code, event.from, event.edge,
                                              &analysis, analysis.context[event.from],
                                              saved, origins);
        PyMem_Free(origins);
        bool same_saves = memcmp(saved,
            analysis.save_tops + (size_t)current * analysis.nsave_columns,
            (size_t)analysis.nsave_columns * sizeof(int)) == 0;
        PyMem_Free(saved);
        if (context < 0 || context != analysis.context[current] || !same_saves) {
            current = -1;
        }
    }
    int best_addr = -1;
    _PyFrameJumpStoppedState selected_phase = phase;
    _PyFrameJumpStoppedState source_phase = {.kind = _PY_FRAME_JUMP_OTHER, .pc = current};
    /* Source-only target selection retains its prior conservative site row,
     * never the transferred POST row or its cancellation authority. */
    if (current >= 0) {
        (void)_PyFrameJump_BindStoppedState(self, &analysis, &source_phase);
    }
    int recipe = 0;
    if (current >= 0 && current < len) {
        if (forced_target >= 0 && forced_target < len) {
            recipe = _PyFrameJump_Plan(self->f_frame, current, forced_target,
                                       &analysis, phase, &plan);
            if (recipe > 0) {
                best_addr = forced_target;
            }
        }
        else {
            int bc_cur = _PyCode_WordOffset(code, current) / (int)sizeof(_Py_CODEUNIT);
            if (self->f_source_event >= 0) {
                _PyIRObservationEvent cur_event;
                _PyIRObservation_Event(&source, (uint32_t)self->f_source_event, &cur_event);
                if (cur_event.offset >= 0) {
                    bc_cur = cur_event.offset;
                }
            }
            bool bc_analyzed = false;
            int preferred = frame_preferred_bytecode_target(
                code, current, bc_cur, self->f_source_event >= 0, new_lineno,
                &bc_analyzed);
            if (bc_analyzed) {
                if (preferred >= 0 && preferred < len) {
                    recipe = _PyFrameJump_Plan(self->f_frame, current, preferred,
                                               &analysis, phase, &plan);
                    if (recipe > 0) {
                        best_addr = preferred;
                    }
                    else if (recipe == 0 &&
                             phase.kind != _PY_FRAME_JUMP_PRE_WORD &&
                             phase.kind != _PY_FRAME_JUMP_COMMITTED)
                    {
                        for (uint32_t j = 0; j < source.nrecords; j++) {
                            _PyIRObservationEvent event;
                            _PyIRObservation_Event(&source, j, &event);
                            if (event.line == new_lineno && event.to == preferred) {
                                recipe = _PyFrameJump_Plan(
                                    self->f_frame, current, event.to,
                                    &analysis, source_phase, &plan);
                                if (recipe > 0) {
                                    best_addr = event.to;
                                    selected_phase = source_phase;
                                }
                                break;
                            }
                        }
                    }
                }
            }
            else {
                for (int i = 0; best_addr < 0 && recipe >= 0 && i < len; i++) {
                    if (lines[i] != new_lineno) {
                        continue;
                    }
                    recipe = _PyFrameJump_Plan(self->f_frame, current, i,
                                               &analysis, phase, &plan);
                    if (recipe != 0) {
                        if (recipe > 0) {
                            best_addr = i;
                        }
                        break;
                    }
                }
                _PyFrameJumpStoppedState source_target_phase =
                    phase.kind == _PY_FRAME_JUMP_PRE_WORD ? phase : source_phase;
                for (uint32_t j = 0;
                     phase.kind != _PY_FRAME_JUMP_COMMITTED && best_addr < 0 &&
                     recipe >= 0 && j < source.nrecords; j++) {
                    _PyIRObservationEvent event;
                    _PyIRObservation_Event(&source, j, &event);
                    if (event.line == new_lineno) {
                        recipe = _PyFrameJump_Plan(self->f_frame, current, event.to,
                                                   &analysis,
                                                   source_target_phase,
                                                   &plan);
                        if (recipe > 0) {
                            best_addr = event.to;
                            selected_phase = source_target_phase;
                            break;
                        }
                    }
                }
            }
        }
    }
    _PyFrameJump_AnalysisClear(&analysis);
    PyMem_Free(lines);
    if (best_addr < 0) {
        _PyFrameJump_PlanClear(&plan);
        if (recipe >= 0) {
            PyErr_SetString(PyExc_ValueError,
                            "jump requires an incoming temporary register owner");
        }
        return -1;
    }
    // Populate any NULL locals that the compiler might have "proven" to exist
    // in the new location. Rather than crashing or changing co_code, just bind
    // None instead:
    int unbound = 0;
    for (int i = 0; i < code->co_nlocalsplus; i++) {
        // Counting every unbound local is overly-cautious, but a full flow
        // analysis (like we do in the compiler) is probably too expensive.
        unbound += PyValue_IsNull(self->f_frame->slots[i]) &&
                   !_PyFrameJump_PlanRestoresLocal(&plan, i);
    }
    if (self->f_lineno_generation == UINT64_MAX) {
        _PyFrameJump_PlanClear(&plan);
        PyErr_SetString(PyExc_OverflowError, "debugger redirect generation exhausted");
        return -1;
    }
    _PyInterpreterFrame *frame = self->f_frame;
    _PyInstr *before_pc = frame->instr_ptr;
    _PyInstr *before_return = frame->return_pc;
    int before_event = self->f_source_event;
    uint64_t before_generation = self->f_lineno_generation;
    if (!warned_already && unbound) {
        const char *e = "assigning None to %d unbound local%s";
        const char *s = (unbound == 1) ? "" : "s";
        if (PyErr_WarnFormat(PyExc_RuntimeWarning, 0, e, unbound, s)) {
            _PyFrameJump_PlanClear(&plan);
            return -1;
        }
        /* Warning hooks may execute Python and redirect this same frame.
         * Match upstream CPython: the outer assignment still commits its
         * target after the warning returns, re-proving owners from the
         * frame's new position before mutating any slot. */
        if (self->f_frame != frame) {
            _PyFrameJump_PlanClear(&plan);
            return 0;
        }
        bool redirected = frame->instr_ptr != before_pc ||
            frame->return_pc != before_return ||
            self->f_source_event != before_event ||
            self->f_lineno_generation != before_generation;
        if (redirected) {
            if (self->f_source_event >= 0) {
                _PyIRObservationEvent event;
                _PyIRObservation_Event(&source, (uint32_t)self->f_source_event, &event);
                current = event.to;
            }
            else {
                current = _PyFrame_InstrOffset(frame, frame->instr_ptr);
            }
            selected_phase.kind = _PY_FRAME_JUMP_PRE_WORD;
        }
        if (_PyFrameJump_Analyze(frame,
                                    selected_phase.kind == _PY_FRAME_JUMP_PRE_WORD,
                                    &analysis) < 0) {
            _PyFrameJump_PlanClear(&plan);
            return -1;
        }
        bool phase_valid = true;
        if (selected_phase.kind != _PY_FRAME_JUMP_OTHER) {
            _PyThreadStateImpl *impl = (_PyThreadStateImpl *)PyThreadState_GET();
            _PyFrameJumpStoppedState fresh = _PyFrameJump_StoppedState(
                self, current, PyThreadState_GET()->what_event,
                impl->observed_frame);
            phase_valid = fresh.kind == selected_phase.kind && fresh.pc == current;
            selected_phase = fresh;
        }
        /* Every view borrows this analysis or its request-owned copied row;
         * the previous analysis was released before preparation callbacks. */
        if (phase_valid) {
            int bound = _PyFrameJump_BindStoppedState(self, &analysis, &selected_phase);
            if (bound < 0) {
                _PyFrameJump_AnalysisClear(&analysis);
                _PyFrameJump_PlanClear(&plan);
                return -1;
            }
            phase_valid = bound > 0;
        }
        /* A source-only target deliberately selected OTHER must not gain
         * cancellation authority merely because preparation called Python. */
        int valid = phase_valid
            ? _PyFrameJump_Plan(frame, current, best_addr, &analysis,
                                   selected_phase, &plan)
            : 0;
        _PyFrameJump_AnalysisClear(&analysis);
        if (valid < 0) {
            _PyFrameJump_PlanClear(&plan);
            return -1;
        }
        if (!valid) {
            _PyFrameJump_PlanClear(&plan);
            PyErr_SetString(PyExc_ValueError,
                            "jump owner state changed during warning");
            return -1;
        }
    }
    int nslots = code->co_framesize - FRAME_SPECIALS_SIZE;
    int fixed = _PyCode_IRFixed(code);
    PyValue *retired = NULL;
    PyValue *restored_values = NULL;
    size_t count = (size_t)(nslots - fixed) + plan.nrestores + 1;
    if (count > SIZE_MAX / sizeof(PyValue)) {
        _PyFrameJump_PlanClear(&plan);
        PyErr_NoMemory();
        return -1;
    }
    retired = PyMem_New(PyValue, Py_MAX(count, (size_t)1));
    restored_values = PyMem_Calloc((size_t)Py_MAX(plan.nrestores, 1), sizeof(PyValue));
    if (retired == NULL || restored_values == NULL) {
        PyMem_Free(retired); PyMem_Free(restored_values);
        _PyFrameJump_PlanClear(&plan);
        PyErr_NoMemory();
        return -1;
    }
    /* No callback is possible between the final proof and the commit. */
    int nretired = 0;
    for (int i = 0; i < plan.nrestores; i++) {
        _PyFrameJumpRestore action = plan.restores[i];
        restored_values[i] = frame->slots[action.home];
        frame->slots[action.home] = PyValue_NULL;
        if (action.local >= 0 && action.local < fixed) {
            retired[nretired++] = frame->slots[action.local];
            frame->slots[action.local] = PyValue_NULL;
        }
    }
    for (int slot = fixed; slot < nslots; slot++) {
        if (!_PyFrameJump_PlanHas(&plan, slot - fixed)) {
            retired[nretired++] = frame->slots[slot];
            frame->slots[slot] = PyValue_NULL;
        }
    }
    for (int i = 0; i < code->co_nlocalsplus; i++) {
        if (PyValue_IsNull(frame->slots[i]) &&
            !_PyFrameJump_PlanRestoresLocal(&plan, i))
        {
            frame->slots[i] = PyValue_None;
        }
    }
    for (int i = 0; i < plan.nrestores; i++) {
        if (plan.restores[i].local >= 0) {
            frame->slots[plan.restores[i].local] = restored_values[i];
            restored_values[i] = PyValue_NULL;
        }
        else {
            PyValue exc_val = restored_values[i];
            restored_values[i] = PyValue_NULL;
            PyThreadState *ts = PyThreadState_GET();
            PyObject *old_exc = ts->exc_info->exc_value;
            if (PyValue_IsNone(exc_val)) {
                ts->exc_info->exc_value = NULL;
                PyValue_CLOSE(exc_val);
            }
            else {
                assert(PyValue_IsObject(exc_val) &&
                       PyExceptionInstance_Check(PyValue_AsKnownObjectBorrow(exc_val)));
                ts->exc_info->exc_value = PyValue_AsKnownObjectSteal(exc_val);
            }
            if (old_exc != NULL) {
                retired[nretired++] = PyValue_FromObjectSteal(old_exc);
            }
        }
    }
    PyMem_Free(restored_values);
    _PyFrameJump_PlanClear(&plan);
    /* Commit the continuation before any closing callback */
    self->f_lineno_generation++;
    bool landing_differs =
        PyCode_Addr2Line(code, _PyCode_WordOffset(code, best_addr)) != new_lineno;
    if (landing_differs) {
        /* Source-only lines (e.g. `pass`) and elided `END_FOR` targets land
         * on the next real word whose own line differs from new_lineno.
         * Keep f_lineno at new_lineno for immediate trace readback and seed
         * f_line_next so the landing word still fires its own LINE event. */
        self->f_lineno = new_lineno;
        self->f_line_next = best_addr;
        self->f_line_previous = new_lineno;
        self->f_line_epoch = code->_co_monitoring ? code->_co_monitoring->line_epoch : 0;
    }
    else {
        self->f_lineno = 0;
        self->f_line_next = -1;
    }
    self->f_frame->return_pc = _PyFrame_InstrAt(self->f_frame, best_addr);
    self->f_source_event = -1;
    self->f_source_event_error = -1;
    self->f_frame->instr_ptr = self->f_frame->return_pc;
    _PyEval_InvalidateSourceErrors(PyThreadState_GET(), self->f_frame);
    /* All surplus owners are detached before the first callback. A nested
     * redirect can now install new owners without later closes clearing them. */
    for (int i = 0; i < nretired; i++) {
        PyValue value = retired[i];
        retired[i] = PyValue_NULL;
        PyValue_XCLOSE(value);
    }
    PyMem_Free(retired);
    return 0;
}

/*[clinic input]
@permit_long_summary
@critical_section
@getter
frame.f_trace as frame_trace

Return the trace function for this frame, or None if no trace function is set.
[clinic start generated code]*/

static PyObject *
frame_trace_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=5475cbfce07826cd input=e4eacf2c68cac577]*/
{
    PyObject* trace = self->f_trace;
    if (trace == NULL) {
        trace = Py_None;
    }
    return Py_NewRef(trace);
}

/*[clinic input]
@permit_long_summary
@critical_section
@setter
@deleter
frame.f_trace as frame_trace
[clinic start generated code]*/

static int
frame_trace_set_impl(PyFrameObject *self, PyObject *value)
/*[clinic end generated code: output=d6fe08335cf76ae4 input=9fb7a5805196eae2]*/
{
    if (value == Py_None) {
        value = NULL;
    }
    if (value != self->f_trace) {
        Py_XSETREF(self->f_trace, Py_XNewRef(value));
        if (value != NULL && self->f_trace_opcodes) {
            return _PyEval_SetOpcodeTrace(self, true);
        }
    }
    return 0;
}

/*[clinic input]
@permit_long_summary
@critical_section
@getter
frame.f_generator as frame_generator

Return the generator or coroutine associated with this frame, or None.
[clinic start generated code]*/

static PyObject *
frame_generator_get_impl(PyFrameObject *self)
/*[clinic end generated code: output=97aeb2392562e55b input=3ffba57ba10f84be]*/
{
    if (self->f_frame->owner == FRAME_OWNED_BY_GENERATOR) {
        PyObject *gen = (PyObject *)_PyGen_GetGeneratorFromFrame(self->f_frame);
        return Py_NewRef(gen);
    }
    Py_RETURN_NONE;
}


static PyGetSetDef frame_getsetlist[] = {
    FRAME_F_BACK_GETSETDEF
    FRAME_F_LOCALS_GETSETDEF
    FRAME_F_LINENO_GETSETDEF
    FRAME_F_TRACE_GETSETDEF
    FRAME_F_LASTI_GETSETDEF
    FRAME_F_GLOBALS_GETSETDEF
    FRAME_F_BUILTINS_GETSETDEF
    _Py_VALUE_GETTER("f_code", frame_code_value,
                     PyDoc_STR("Return the code object being executed in this frame."),
                     NULL),
    FRAME_F_TRACE_OPCODES_GETSETDEF
    FRAME_F_GENERATOR_GETSETDEF
    {0}
};

static Py_NO_INLINE void
frame_dealloc_owned(PyFrameObject *f, _PyInterpreterFrame *frame,
                    PyObject **observers, size_t nobservers)
{
    assert(frame->frame_obj == NULL);
    FT_CLEAR_WEAKREFS((PyObject *)f, f->f_weakreflist);
    Py_CLEAR(frame->f_funcobj);
    _PyFrame_ClearLocals(frame);
    for (size_t i = 0; i < nobservers; i++) {
        Py_CLEAR(observers[i]);
    }
    /* Code also owns constants with finalizers: close it last. */
    Py_CLEAR(frame->f_executable);
}

static void
frame_dealloc(PyObject *op)
{
    /* It is the responsibility of the owning generator/coroutine
     * to have cleared the generator pointer */
    PyFrameObject *f = PyFrameObject_CAST(op);
    if (_PyObject_GC_IS_TRACKED(f)) {
        _PyObject_GC_UNTRACK(f);
    }

    /* This refcount-zero object has no Python observer that can mutate its
     * bindings. Move metadata owners to actual native workspace before any
     * callback; the untracked object's fields are not conservative roots. */
    PyObject *observers[] = {
        (PyObject *)f->f_back, f->f_trace, f->f_locals, f->f_extra_locals,
        f->f_locals_cache,
    };
    f->f_back = NULL;
    f->f_trace = NULL;
    f->f_locals = NULL;
    f->f_extra_locals = NULL;
    f->f_locals_cache = NULL;
    _PyFrameParked *parked = f->f_parked;
    f->f_parked = NULL;

    /* GH-106092: If f->f_frame was on the stack and we reached the maximum
     * nesting depth for deallocations, the trashcan may have delayed this
     * deallocation until after f->f_frame is freed. Avoid dereferencing
     * f->f_frame unless we know it still points to valid memory. */
    _PyInterpreterFrame *frame = (_PyInterpreterFrame *)f->_f_frame_data;

    /* Kill all local variables including specials, if we own them */
    if (f->f_frame == frame && frame->owner == FRAME_OWNED_BY_FRAME_OBJECT) {
        frame_dealloc_owned(f, frame, observers, Py_ARRAY_LENGTH(observers));
    }
    else {
        FT_CLEAR_WEAKREFS(op, f->f_weakreflist);
        for (size_t i = 0; i < Py_ARRAY_LENGTH(observers); i++) {
            Py_CLEAR(observers[i]);
        }
    }
    _PyFrame_CloseParked(parked);
    PyObject_GC_Del(f);
}

static int
frame_traverse(PyObject *op, visitproc visit, void *arg)
{
    PyFrameObject *f = PyFrameObject_CAST(op);
    Py_VISIT(f->f_back);
    Py_VISIT(f->f_trace);
    Py_VISIT(f->f_locals);
    Py_VISIT(f->f_extra_locals);
    Py_VISIT(f->f_locals_cache);
    if (f->f_parked != NULL) {
        for (Py_ssize_t i = 0; i < f->f_parked->length; i++) {
            Py_VISIT(f->f_parked->items[i]);
        }
    }
    if (f->f_frame->owner != FRAME_OWNED_BY_FRAME_OBJECT) {
        return 0;
    }
    assert(f->f_frame->frame_obj == NULL);
    return _PyFrame_Traverse(f->f_frame, visit, arg);
}

static int
frame_tp_clear(PyObject *op)
{
    PyFrameObject *f = PyFrameObject_CAST(op);
    f->f_line_next = -1;
    Py_CLEAR(f->f_trace);
    Py_CLEAR(f->f_locals);
    Py_CLEAR(f->f_extra_locals);
    Py_CLEAR(f->f_locals_cache);
    _PyFrame_CloseParked(_PyFrame_TakeParked(f));

    _PyFrame_ClearLocals(f->f_frame);
    return 0;
}

/*[clinic input]
@critical_section
frame.clear

Clear all references held by the frame.
[clinic start generated code]*/

static PyValue
frame_clear_impl(PyFrameObject *self)
/*[clinic end generated code: output=67ecc9b5510d6379 input=c358f9cff5f9b681]*/
{
    if (self->f_frame->owner == FRAME_OWNED_BY_GENERATOR) {
        PyGenObject *gen = _PyGen_GetGeneratorFromFrame(self->f_frame);
        if (_PyGen_ClearFrame(gen) < 0) {
            return PyValue_NULL;
        }
    }
    else if (self->f_frame->owner == FRAME_OWNED_BY_THREAD) {
        PyErr_SetString(PyExc_RuntimeError,
                        "cannot clear an executing frame");
        return PyValue_NULL;
    }
    else {
        assert(self->f_frame->owner == FRAME_OWNED_BY_FRAME_OBJECT);
        (void)frame_tp_clear((PyObject *)self);
    }
    return PyValue_None;
}

/*[clinic input]
@critical_section
frame.__sizeof__

Return the size of the frame in memory, in bytes.
[clinic start generated code]*/

static PyValue
frame___sizeof___impl(PyFrameObject *self)
/*[clinic end generated code: output=c02939d1ade9b39e input=908f90a83e73131d]*/
{
    Py_ssize_t res;
    res = offsetof(PyFrameObject, _f_frame_data) + offsetof(_PyInterpreterFrame, slots);
    PyCodeObject *code = _PyFrame_GetCode(self->f_frame);
    res += _PyFrame_NumSlotsForCodeObject(code) * sizeof(PyObject *);
    return PyValue_FromInt64(res);
}

/*[clinic input]
@critical_section
frame.__repr__
[clinic start generated code]*/

static PyObject *
frame_repr_impl(PyFrameObject *self)
/*[clinic end generated code: output=6dc361d24ba61076 input=cea0fd14e4749a55]*/
{
    int lineno = PyFrame_GetLineNumber(self);
    PyCodeObject *code = _PyFrame_GetCode(self->f_frame);
    return PyUnicode_FromFormat(
        "<frame at %p, file %R, line %d, code %S>",
        self, code->co_filename, lineno, code->co_name);
}

static PyMethodDef frame_methods[] = {
    FRAME_CLEAR_METHODDEF
    FRAME___SIZEOF___METHODDEF
    {NULL, NULL}  /* sentinel */
};

PyTypeObject PyFrame_Type = {
    PyVarObject_HEAD_INIT(&PyType_Type, 0)
    "frame",
    offsetof(PyFrameObject, _f_frame_data) +
    offsetof(_PyInterpreterFrame, slots),
    sizeof(PyObject *),
    frame_dealloc,                              /* tp_dealloc */
    0,                                          /* tp_vectorcall_offset */
    0,                                          /* tp_getattr */
    0,                                          /* tp_setattr */
    0,                                          /* tp_as_async */
    frame_repr,                                 /* tp_repr */
    0,                                          /* tp_as_number */
    0,                                          /* tp_as_sequence */
    0,                                          /* tp_as_mapping */
    0,                                          /* tp_hash */
    0,                                          /* tp_call */
    0,                                          /* tp_str */
    PyObject_GenericGetAttr,                    /* tp_getattro */
    PyObject_GenericSetAttr,                    /* tp_setattro */
    0,                                          /* tp_as_buffer */
    Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,/* tp_flags */
    0,                                          /* tp_doc */
    frame_traverse,                             /* tp_traverse */
    frame_tp_clear,                             /* tp_clear */
    0,                                          /* tp_richcompare */
    OFF(f_weakreflist),                         /* tp_weaklistoffset */
    0,                                          /* tp_iter */
    0,                                          /* tp_iternext */
    frame_methods,                              /* tp_methods */
    frame_memberlist,                           /* tp_members */
    frame_getsetlist,                           /* tp_getset */
    0,                                          /* tp_base */
    0,                                          /* tp_dict */
};

static void
init_frame(PyThreadState *tstate, _PyInterpreterFrame *frame,
           PyFunctionObject *func)
{
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    /* This is the direct heap initializer. Escape/generator destinations
     * instead receive a complete move and need no preliminary fill. */
    for (int i = 0; i < _PyFrame_NumSlotsForCodeObject(code); i++) {
        frame->slots[i] = PyValue_NULL;
    }
    int rc = _PyFrame_Initialize(tstate, frame, PyValue_DUP(PyValue_FromObjectBorrow(func)),
                                 NULL, code, NULL);
    assert(rc == 0);
    (void)rc;
}

PyFrameObject*
_PyFrame_New_NoTrack(PyCodeObject *code)
{
    CALL_STAT_INC(frame_objects_created);
    /* Pin any FAST execution image before computing frame storage extent so
     * detached/exposed heap frames never mismatch co_framesize or ir_words. */
    _PyCode_PinExecImage((_PyCodeExec *)FT_ATOMIC_LOAD_PTR_ACQUIRE(code->_co_exec));
    int slots = _PyFrame_NumSlotsForCodeObject(code);
    PyFrameObject *f = PyObject_GC_NewVar(PyFrameObject, &PyFrame_Type, slots);
    if (f == NULL) {
        return NULL;
    }
    f->f_back = NULL;
    f->f_trace = NULL;
    f->f_trace_lines = 1;
    f->f_trace_opcodes = 0;
    f->f_lineno = 0;
    f->f_source_event = -1;
    f->f_source_event_error = -1;
    f->f_line_next = -1;
    f->f_line_previous = -1;
    f->f_line_epoch = 0;
    f->f_lineno_generation = 0;
    f->f_locals = NULL;
    f->f_extra_locals = NULL;
    f->f_locals_cache = NULL;
    f->f_parked = NULL;
    f->f_weakreflist = NULL;
    return f;
}

/* Legacy API */
PyFrameObject*
PyFrame_New(PyThreadState *tstate, PyCodeObject *code,
            PyObject *globals, PyObject *locals)
{
    PyObject *builtins = _PyDict_LoadBuiltinsFromGlobals(globals);
    if (builtins == NULL) {
        return NULL;
    }
    PyFrameConstructor desc = {
        .fc_globals = globals,
        .fc_builtins = builtins,
        .fc_name = code->co_name,
        .fc_qualname = code->co_name,
        .fc_code = (PyObject *)code,
        .fc_defaults = NULL,
        .fc_kwdefaults = NULL,
        .fc_closure = NULL
    };
    PyFunctionObject *func = _PyFunction_FromConstructor(&desc);
    _Py_DECREF_BUILTINS(builtins);
    if (func == NULL) {
        return NULL;
    }
    _PyCodeExec *exec = _PyCode_GetExec(code);
    if (exec == NULL) {
        Py_DECREF(func);
        return NULL;
    }
    _PyCode_PinExecImage(exec);
    PyFrameObject *f = _PyFrame_New_NoTrack(code);
    if (f == NULL) {
        Py_DECREF(func);
        return NULL;
    }
    init_frame(tstate, (_PyInterpreterFrame *)f->_f_frame_data, func);
    f->f_frame = (_PyInterpreterFrame *)f->_f_frame_data;
    f->f_frame->owner = FRAME_OWNED_BY_FRAME_OBJECT;
    f->f_locals = Py_XNewRef(locals);
    Py_INCREF(f->f_frame->f_executable);
    // This frame needs to be "complete", so pretend that the first RESUME ran:
    f->f_frame->instr_ptr = f->f_frame->ir_words + _PyCode_FirstTraceable(code) + 1;
    assert(!_PyFrame_IsIncomplete(f->f_frame));
    Py_DECREF(func);
    _PyObject_GC_TRACK(f);
    return f;
}

// Return 1 and set *pvalue to a new reference (NULL if the variable is
// unset), 0 if the variable is skipped, or -1 with an exception set.
static int
frame_get_var(_PyInterpreterFrame *frame, PyCodeObject *co, int i,
              PyObject **pvalue)
{
    _PyLocals_Kind kind = _PyLocals_GetKind(co->co_localspluskinds, i);

    /* If the namespace is unoptimized, then one of the
       following cases applies:
       1. It does not contain free variables, because it
          uses import * or is a top-level namespace.
       2. It is a class namespace.
       We don't want to accidentally copy free variables
       into the locals dict used by the class.
    */
    if (kind & CO_FAST_FREE && !(co->co_flags & CO_OPTIMIZED)) {
        return 0;
    }

    PyObject *value = NULL;
    {
        if (PyValue_IsInline(frame->slots[i])) {
            value = _PyValue_AsObjectAt(frame->slots[i], BOX_SITE_FRAME);
            if (value == NULL) {
                return -1;
            }
            *pvalue = value;
            return 1;
        }
        value = PyValue_AsKnownObjectBorrow(frame->slots[i]);
        if (kind & CO_FAST_FREE) {
            // The cell was set when the frame was entered.
            assert(value != NULL && PyCell_Check(value));
            PyValue cv = _PyCell_GetValue((PyCellObject *)value);
            value = PyValue_IsNull(cv) ? NULL : _PyValue_AsObjectAt(cv, BOX_SITE_CELL);
            PyValue_XCLOSE(cv);
        }
        else if (kind & CO_FAST_CELL) {
            if (value != NULL) {
                if (PyCell_Check(value)) {
                    assert(!_PyFrame_IsIncomplete(frame));
                    PyValue cv = _PyCell_GetValue((PyCellObject *)value);
                    value = PyValue_IsNull(cv) ? NULL : _PyValue_AsObjectAt(cv, BOX_SITE_CELL);
                    PyValue_XCLOSE(cv);
                }
                else {
                    // (likely) Otherwise it is an arg (kind & CO_FAST_LOCAL),
                    // with the initial value set when the frame was created...
                    // (unlikely) ...or it was set via the f_locals proxy.
                    Py_INCREF(value);
                }
            }
        }
        else {
            Py_XINCREF(value);
        }
    }
    if (value == NULL && PyErr_Occurred()) {
        return -1;
    }
    *pvalue = value;
    return 1;
}


bool
_PyFrame_HasHiddenLocals(_PyInterpreterFrame *frame)
{
    /*
     * This function returns if there are hidden locals introduced by PEP 709,
     * which are the isolated fast locals for inline comprehensions
     */
    PyCodeObject* co = _PyFrame_GetCode(frame);

    for (int i = 0; i < co->co_nlocalsplus; i++) {
        _PyLocals_Kind kind = _PyLocals_GetKind(co->co_localspluskinds, i);

        if (kind & CO_FAST_HIDDEN) {
            if (framelocalsproxy_hasval(frame, co, i)) {
                return true;
            }
        }
    }

    return false;
}


PyObject *
_PyFrame_GetLocals(_PyInterpreterFrame *frame)
{
    PyFrameObject *f = _PyFrame_GetFrameObject(frame);
    if (f == NULL) {
        return NULL;
    }
    PyCodeObject *co = _PyFrame_GetCode(frame);
    if (!(co->co_flags & CO_OPTIMIZED) && !_PyFrame_HasHiddenLocals(frame)) {
        if (f->f_locals == NULL) {
            // We found cases when f_locals is NULL for non-optimized code.
            // We fill the f_locals with an empty dict to avoid crash until
            // we find the root cause.
            f->f_locals = PyDict_New();
            if (f->f_locals == NULL) {
                return NULL;
            }
            if (!_PyObject_GC_IS_TRACKED((PyObject *)f)) {
                _PyObject_GC_TRACK((PyObject *)f);
            }
        }
        return Py_NewRef(f->f_locals);
    }

    return _PyFrameLocalsProxy_New(f);
}


PyObject *
PyFrame_GetVar(PyFrameObject *frame_obj, PyObject *name)
{
    if (!PyUnicode_Check(name)) {
        PyErr_Format(PyExc_TypeError, "name must be str, not %s",
                     Py_TYPE(name)->tp_name);
        return NULL;
    }

    _PyInterpreterFrame *frame = frame_obj->f_frame;

    PyCodeObject *co = _PyFrame_GetCode(frame);
    for (int i = 0; i < co->co_nlocalsplus; i++) {
        PyObject *var_name = _PyTuple_GET_OBJECT(co->co_localsplusnames, i);
        if (!_PyUnicode_Equal(var_name, name)) {
            continue;
        }

        PyObject *value;
        int r = frame_get_var(frame, co, i, &value);
        if (r < 0) {
            return NULL;
        }
        if (r == 0) {
            break;
        }
        if (value == NULL) {
            break;
        }
        return value;
    }

    PyErr_Format(PyExc_NameError, "variable %R does not exist", name);
    return NULL;
}


PyObject *
PyFrame_GetVarString(PyFrameObject *frame, const char *name)
{
    PyObject *name_obj = PyUnicode_FromString(name);
    if (name_obj == NULL) {
        return NULL;
    }
    PyObject *value = PyFrame_GetVar(frame, name_obj);
    Py_DECREF(name_obj);
    return value;
}


int
PyFrame_FastToLocalsWithError(PyFrameObject *f)
{
    // Nothing to do here, as f_locals is now a write-through proxy in
    // optimized frames. Soft-deprecated, since there's no maintenance hassle.
    return 0;
}

void
PyFrame_FastToLocals(PyFrameObject *f)
{
    // Nothing to do here, as f_locals is now a write-through proxy in
    // optimized frames. Soft-deprecated, since there's no maintenance hassle.
    return;
}

void
PyFrame_LocalsToFast(PyFrameObject *f, int clear)
{
    // Nothing to do here, as f_locals is now a write-through proxy in
    // optimized frames. Soft-deprecated, since there's no maintenance hassle.
    return;
}

int
_PyFrame_IsEntryFrame(PyFrameObject *frame)
{
    assert(frame != NULL);
    _PyInterpreterFrame *f = frame->f_frame;
    assert(!_PyFrame_IsIncomplete(f));
    return f->previous && f->previous->owner == FRAME_OWNED_BY_INTERPRETER;
}

PyCodeObject *
PyFrame_GetCode(PyFrameObject *frame)
{
    assert(frame != NULL);
    PyObject *code;
    Py_BEGIN_CRITICAL_SECTION(frame);
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    code = Py_NewRef(_PyFrame_GetCode(frame->f_frame));
    Py_END_CRITICAL_SECTION();
    return (PyCodeObject *)code;
}


PyFrameObject*
PyFrame_GetBack(PyFrameObject *frame)
{
    assert(frame != NULL);
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    PyFrameObject *back = frame->f_back;
    if (back == NULL) {
        _PyInterpreterFrame *prev = frame->f_frame->previous;
        prev = _PyFrame_GetFirstComplete(prev);
        if (prev) {
            back = _PyFrame_GetFrameObject(prev);
            if (back == NULL) {
                return NULL;
            }
        }
    }
    return (PyFrameObject*)Py_XNewRef(back);
}

PyObject*
PyFrame_GetLocals(PyFrameObject *frame)
{
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    return frame_locals_get((PyObject *)frame, NULL);
}

PyObject*
PyFrame_GetGlobals(PyFrameObject *frame)
{
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    return frame_globals_get((PyObject *)frame, NULL);
}

PyObject*
PyFrame_GetBuiltins(PyFrameObject *frame)
{
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    return frame_builtins_get((PyObject *)frame, NULL);
}

int
PyFrame_GetLasti(PyFrameObject *frame)
{
    int ret;
    Py_BEGIN_CRITICAL_SECTION(frame);
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    ret = PyUnstable_InterpreterFrame_GetLasti(frame->f_frame);
    Py_END_CRITICAL_SECTION();
    return ret;
}

PyObject *
PyFrame_GetGenerator(PyFrameObject *frame)
{
    assert(!_PyFrame_IsIncomplete(frame->f_frame));
    return frame_generator_get((PyObject *)frame, NULL);
}
