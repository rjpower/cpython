/*
 * Owns out-of-line attribute, super(), and special-method ROP runtime leaf functions.
 * Layer 1 — implements pycore_rop_externs_attr.h leaves called by generated ROP handlers.
 * Invariant — every lookup and store leaves either a valid owned result or a clean pending exception.
 * Excludes fast inline shape guards and call-site helpers, which live in pycore_rop_externs_attr.h.
 */

/* Out-of-line ROP leaf externs for attribute, super, and special-method lookup
 * (attrs.rop, getattr.rop). */

#include "ceval_shared.h"

/* ---- Python/register_ops/attrs.rop ---- */

Py_NO_INLINE int
_PyRop_SetAttr(PyValueBorrow owner, PyObject *name, PyValueBorrow value)
{
    return (_PyValue_SetAttr)(owner, name, value);
}

/* The deletion protocol: a store of no value */
Py_NO_INLINE int
_PyRop_DelAttr(PyValueBorrow owner, PyObject *name)
{
    return (_PyValue_SetAttr)(owner, name, PyValue_Borrow(PyValue_NULL));
}

Py_NO_INLINE PyValue
_PyRop_SuperLookup(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, false, name,
                            false);
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, false, name,
                            true);
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, true, name,
                            false);
}

Py_NO_INLINE PyValue
_PyRop_SuperLookupExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name)
{
    return rop_super_lookup(tstate, frame, site, global_super, cls, self, true, name,
                            true);
}

/* The method forms of the lookups above: the attribute is bound, so the call
 * has no receiver of its own */
#define ROP_SUPER_METHOD_WRAPPER(name, from)                                  \
        Py_NO_INLINE PyValue                                               \
    name(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,   \
         PyValueBorrow global_super, PyValueBorrow cls,                       \
         PyValueBorrow self_in, PyObject *attr_name, PyValue *self)           \
    {                                                                         \
        *self = PyValue_NULL;                                                 \
        return from(tstate, frame, site, global_super, cls, self_in,          \
                    attr_name);                                               \
    }
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethod, _PyRop_SuperLookup)
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethodObserved, _PyRop_SuperLookupObserved)
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethodExplicit, _PyRop_SuperLookupExplicit)
ROP_SUPER_METHOD_WRAPPER(_PyRop_SuperMethodExplicitObserved,
                         _PyRop_SuperLookupExplicitObserved)
#undef ROP_SUPER_METHOD_WRAPPER
/* super(...).name without the super object, as LOAD_SUPER_ATTR_ATTR did.  The
 * parts are borrowed: the row retires them. */
Py_NO_INLINE PyValue
_PyRop_SuperLookupBuiltin(PyValueBorrow global_super, PyValueBorrow cls,
                          PyValueBorrow self, PyObject *name)
{
    (void)global_super;
    _PyStatusValue found = _PySuper_LookupValue(
        (PyTypeObject *)PyValue_AsKnownObjectBorrow(cls), self, name, 0);
    if (found.status < 0) {
        return PyValue_NULL;
    }
    return found.value;
}

/* LOAD_SUPER_ATTR_METHOD: an unbound method comes with the receiver as the
 * call's self, a new reference to the borrowed receiver; a bound result has
 * no receiver.  Only a receiver whose type has the generic getattro can have
 * a method returned unbound.  The parts are borrowed: the row retires them. */
Py_NO_INLINE PyValue
_PyRop_SuperLookupBuiltinMethod(PyValueBorrow global_super, PyValueBorrow cls,
                                PyValueBorrow self, PyObject *name,
                                PyValue *self_out)
{
    (void)global_super;
    *self_out = PyValue_NULL;
    _PyStatusValue found = _PySuper_LookupValue(
        (PyTypeObject *)PyValue_AsKnownObjectBorrow(cls), self, name,
        PyValue_TYPE(self)->tp_getattro == PyObject_GenericGetAttr);
    if (found.status < 0) {
        return PyValue_NULL;
    }
    if (found.status > 0) {
        *self_out = PyValue_DUP(self);
    }
    return found.value;
}

/* The method of a special name on the receiver's type.  The lookup works on
 * a counted copy of the receiver, which it keeps (*self) when the method is
 * unbound and closes when the method is bound.  A missing method raises the
 * protocol's TypeError, naming the asynchronous protocol when the type has
 * it. */
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_LookupSpecial(PyValueBorrow obj, uint32_t which, PyValue *self)
{
    PyThreadState *tstate = _PyThreadState_GET();
    PyValue receiver = PyValue_DUP(obj);
    PyValue method = PyValue_NULL;
    int rc = _PyObject_LookupSpecialMethod(NULL, _Py_SpecialMethods[which].name,
                                           &method, &receiver);
    *self = PyValue_NULL;
    if (rc <= 0) {
        if (rc == 0) {
            PyTypeObject *owner_type = PyValue_TYPE(receiver);
            const char *errfmt = _PyEval_SpecialMethodCanSuggest(owner_type, which)
                ? _Py_SpecialMethods[which].error_suggestion
                : _Py_SpecialMethods[which].error;
            assert(!_PyErr_Occurred(tstate));
            assert(errfmt != NULL);
            _PyErr_Format(tstate, PyExc_TypeError, errfmt, owner_type);
        }
        PyValue_XCLOSE(receiver);
        return PyValue_NULL;
    }
    *self = receiver;
    return method;
}

/* super(class, self), or super() when the class was implied; the class and
 * the receiver are counted for the call as its argument vector needs. */
Py_NO_INLINE PyValue
_PyRop_SuperCall(PyValueBorrow sup, PyValueBorrow cls, PyValueBorrow self,
                 bool explicit)
{
    PyValue stack[] = {PyValue_DUP(cls), PyValue_DUP(self)};
    PyValue super = _PyValue_Vectorcall(sup, stack, explicit ? 2 : 0, NULL);
    PyValue_CLOSE(stack[1]);
    PyValue_CLOSE(stack[0]);
    return super;
}
