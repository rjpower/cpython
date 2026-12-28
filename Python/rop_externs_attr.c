/*
 * Out-of-line runtime leaves for attribute stores/deletes, super() lookup, and
 * special-method lookup backing attrs.rop, getattr.rop, and names.rop, as
 * declared in Include/internal/pycore_rop_externs_attr.h.
 *
 * Every leaf leaves either a valid owned result (or 0 status) or a clean
 * pending exception. Fast inline shape guards and call-site helpers live in
 * pycore_rop_externs_attr.h.
 */

#include "ceval_shared.h"
#include "pycore_finalizer_queue.h" // _PyFinalizerQueue_Pending()
#include "pycore_interp.h"          // _PyInterpreterState_CallsHooked()
#include "pycore_typecache.h"       // _PyTypeCache_LookupResult()
#include "pycore_value_ops.h"       // _PyValue_GetAttr(), _PyObject_GenericGetAttrValue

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

/* ---- Canonical PYJIT_EXTERN attribute & recipe definitions ---- */

PYJIT_EXTERN(bool)
_PyAttr_PolyShape(_PyInterpreterFrame *frame, const _PyFbAttr *fb,
                  PyObject *o, _PyAttrRecipe *out)
{
#ifdef Py_SHAPES
    uint32_t version = FT_ATOMIC_LOAD_UINT_RELAXED(Py_TYPE(o)->tp_version_tag);
    int i = _PyAttr_PolyRow(frame, fb, version);
    if (i < 0) {
        return false;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    if (poly->payload[i].read_kind != _Py_FB_READ_SHAPE
        || _PyObject_Shape(o) != poly->aux[i])
    {
        return false;
    }
    out->type_version = version;
    out->aux = poly->aux[i];
    out->offset = poly->index[i];
    out->read_kind = _Py_FB_READ_SHAPE;
    out->values_layout = true;
    return true;
#else
    (void)frame;
    (void)fb;
    (void)o;
    (void)out;
    return false;
#endif
}

PYJIT_EXTERN(bool)
_PyAttr_PolyMethod(_PyInterpreterFrame *frame, const _PyFbAttr *fb,
                   PyObject *o, _PyAttrRecipe *out)
{
    uint32_t version = FT_ATOMIC_LOAD_UINT_RELAXED(Py_TYPE(o)->tp_version_tag);
    int i = _PyAttr_PolyRow(frame, fb, version);
    if (i < 0) {
        return false;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    out->type_version = version;
    out->aux = 0;
    out->offset = 0;
    out->read_kind = 0;
    out->values_layout = poly->handler[i] == ROP_HANDLER_GetMethod_MethodValues;
    out->class_value = poly->payload[i].class_value;
    return true;
}

PYJIT_EXTERN(void)
_PyAttr_AppendShapeSlot(PyValueBorrow owner, _PyAttrRecipe r)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyDictValues *values = _PyObject_InlineValues(o);
    PyValue *slot = _PyObject_ValueSlot(o, r.offset);
    _PyDictValues_AddToInsertionOrder(values, slot - values->values);
    _PyDictValues_SetShape(values, (uint8_t)r.shape_to);
}

PYJIT_EXTERN(bool)
(_PyDict_ReadableUnlocked)(const PyDictObject *dict)
{
    return _PyDict_ReadableUnlocked_inline(dict);
}

PYJIT_EXTERN(PyValueBorrow)
_PyAttr_ClassMethodFunction(_PyAttrRecipe r)
{
    PyValueBorrow none = PyValue_Borrow(PyValue_NULL);
    PyObject *cm = PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value));
    if (!Py_IS_TYPE(cm, &PyClassMethod_Type)) {
        return none;
    }
    PyObject *target = _PyClassMethod_GetFunc(cm);
    if (target == NULL || !Py_IS_TYPE(target, &PyFunction_Type)) {
        return none;
    }
    return PyValue_Borrow(PyValue_FromObjectBorrow(target));
}

PYJIT_EXTERN(PyValue)
_PyAttr_GetMethod(PyValueBorrow obj, PyObject *name, PyValue *self)
{
    _PyStatusValue r = (_PyValue_GetMethod)(obj, name);
    *self = PyValue_NULL;
    if (r.status < 0) {
        return PyValue_NULL;
    }
    if (r.status == 1) {
        *self = PyValue_DUP(obj);
    }
    return r.value;
}

PYJIT_EXTERN(PyValue)
_PyAttr_GetSetRead(_PyAttrRecipe r, PyValueBorrow owner)
{
    PyValueBorrow descr = _PyValueGuarded_LoadObject(r.class_value);
    return (_PyGetSet_ValueRead)(PyValue_AsKnownObjectBorrow(descr), owner);
}

PYJIT_EXTERN(bool)
(_PyRop_SuperBuiltinReady)(PyValueBorrow sup, PyValueBorrow cls)
{
    return _PyRop_SuperBuiltinReady_inline(sup, cls);
}

PYJIT_EXTERN(int)
(_PyRop_ClassifySuper)(PyValueBorrow sup, PyValueBorrow cls, _PyInstr *site,
                       const _PyFbUnary *fb)
{
    return _PyRop_ClassifySuper_inline(sup, cls, site, fb);
}

PYJIT_EXTERN(bool)
_PyRop_ValuesSlotReady(PyObject *o, _PyAttrRecipe r)
{
    if (Py_UNLIKELY((_PyObject_InlineValues(o)->alloc_bucket &
                     DICTVALUES_PRELOWER_TRACKED_BIT) != 0))
    {
        return false;
    }
    if (!PyValue_IsNull(*_PyObject_ValueSlot(o, r.offset))) {
        return true;
    }
    return !_PyAttr_ShapeTransitionMissing(o, r);
}

PYJIT_EXTERN(void)
_PyRop_MaybeAppendValuesSlot(PyValueBorrow owner, _PyAttrRecipe r, PyValue old)
{
    if (PyValue_IsNull(old)) {
        _PyAttr_AppendValuesSlot(owner, r);
    }
}

PYJIT_EXTERN(bool)
_PyRop_StoreHintedLocked(PyValueBorrow owner, PyObject *name,
                         _PyAttrRecipe r, PyValueBorrow x, PyValue *old)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyDictObject *dict = _PyObject_GetManagedDict(o);
    if (dict == NULL || !LOCK_OBJECT(dict)) {
        return false;
    }
    if (!_PyAttr_InstanceVersion(o, r) || !_PyAttr_HintStoreReady(o, name, r)) {
        UNLOCK_OBJECT(dict);
        return false;
    }
#ifdef _Py_NO_GC_HEAD
    if (Py_UNLIKELY(!_PyObject_GC_IS_TRACKED(dict) &&
                    PyValue_IsObject(x) &&
                    _PyObject_GC_MAY_BE_TRACKED(PyValue_AsKnownObjectBorrow(x))))
    {
        _PyObject_GC_TRACK(dict);
    }
#endif
    *old = _PyAttr_StoreHinted(owner, r, x);
    UNLOCK_OBJECT(dict);
    return true;
}

PYJIT_EXTERN(bool)
_PyAttr_PolyInstance(_PyInterpreterFrame *frame, const _PyFbAttr *fb,
                     PyObject *o, _PyAttrRecipe *out)
{
    uint32_t version = FT_ATOMIC_LOAD_UINT_RELAXED(Py_TYPE(o)->tp_version_tag);
    if (version == 0 || fb->h.poly == 0) {
        return false;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        if (poly->type_version[i] == version &&
            (poly->handler[i] == ROP_HANDLER_GetAttr_Shape ||
             poly->handler[i] == ROP_HANDLER_GetAttr_Instance))
        {
            out->type_version = version;
            out->aux = 0;
            out->offset = poly->index[i];
            out->read_kind = 0;
            out->values_layout = true;
            return true;
        }
    }
    return false;
}

PYJIT_EXTERN(bool)
_PyAttr_FrameReady(PyThreadState *tstate, _PyAttrRecipe r)
{
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(
        _PyValueGuarded_LoadObject(r.class_value));
    return _PyFunction_IsVersionValid(r.aux) &&
        func->func_version == r.aux &&
        _PyThreadState_HasStackSpace(
            tstate, ((PyCodeObject *)func->func_code)->co_framesize);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushProperty(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue owner, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        NULL);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushGetattribute(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue owner, PyObject *name, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        name);
}

PYJIT_EXTERN(bool)
_PyAttr_FrameClaimable(PyThreadState *tstate, PyValueBorrow owner, PyObject *name)
{
    if (!_PyRop_IsObject(owner) || IS_PEP523_HOOKED(tstate) ||
        !_PyRop_RecursionBudget(tstate, tstate->current_frame))
    {
        return false;
    }
    PyObject *owner_o = PyValue_AsKnownObjectBorrow(owner);
    PyTypeObject *type = Py_TYPE(owner_o);
    bool getattribute;
    uint8_t attr_flags = FT_ATOMIC_LOAD_UINT8(type->_tp_attr_flags);
    if (attr_flags & _Py_TPATTR_NO_FRAME_TARGET) {
        assert(_PyAttr_FrameTarget(owner_o, name, &getattribute) == NULL);
        return false;
    }
    if ((attr_flags & _Py_TPATTR_PROP_BLOOM) && PyUnicode_CheckExact(name)) {
        Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
        if (hash != -1 &&
            (FT_ATOMIC_LOAD_UINT32_RELAXED(type->_tp_prop_bloom) &
             _PyType_PropBloomBit(hash)) == 0)
        {
            assert(_PyAttr_FrameTarget(owner_o, name, &getattribute) == NULL);
            return false;
        }
    }
    if (!_PyAttr_FrameTargetPossible(owner_o, name)) {
        assert(_PyAttr_FrameTarget(owner_o, name, &getattribute) == NULL);
        return false;
    }
    PyObject *func = _PyAttr_FrameTarget(owner_o, name, &getattribute);
    return func != NULL && _PyThreadState_HasStackSpace(
        tstate, ((PyCodeObject *)((PyFunctionObject *)func)->func_code)->co_framesize);
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue owner, PyObject *name)
{
    bool getattribute;
    PyObject *func = _PyAttr_FrameTarget(PyValue_AsKnownObjectBorrow(owner), name,
                                         &getattribute);
    assert(func != NULL);
    return _PyAttr_PushFunction(tstate, frame, owner, func,
                                getattribute ? name : NULL);
}

PYJIT_EXTERN(bool)
(_PyAttr_MayClaimFrame)(PyThreadState *tstate, _PyInterpreterFrame *frame,
                        const _PyFbAttr *fb, PyValueBorrow owner,
                        PyObject *name)
{
    return _PyAttr_MayClaimFrame_inline(tstate, frame, fb, owner, name);
}

/* Unified single-lookup attribute read or Python frame claim for GetAttr.Generic
 * after _PyAttr_MayClaimFrame() accepted.  Fast-rejects __getattr__-hooked types
 * and non-property type-cache hits straight to _PyValue_GetAttr() without
 * invoking _PyAttr_FrameTarget().  When a Python property getter or overridden
 * __getattribute__ is claimable, returns status 1 with an owned reference to
 * the function so _PyAttr_PushClaimedFrame() pushes the frame without
 * performing a second MRO lookup. */
PYJIT_EXTERN(_PyStatusValue)
_PyAttr_GetAttrOrFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow owner, PyObject *name)
{
    if (!_PyAttr_OwnerMayClaimFrame_inline(tstate, frame, owner, name) ||
        Py_UNLIKELY(_PyFinalizerQueue_Pending(tstate)))
    {
        goto fallback_getattr;
    }

    PyObject *owner_o = PyValue_AsKnownObjectBorrow(owner);
    PyTypeObject *type = Py_TYPE(owner_o);
    getattrofunc slot = type->tp_getattro;
    if (slot == _Py_slot_tp_getattr_hook) {
        _PyTypeCacheResult hit = _PyTypeCache_LookupResult(
            type, &_Py_ID(__getattr__));
        if (hit.version != 0 && !PyValue_IsNull(hit.value)) {
            goto fallback_getattr;
        }
    }
    else if (slot != _Py_slot_tp_getattro) {
        if (_PyType_VALUE_SLOT(type, getattro) != _PyObject_GenericGetAttrValue) {
            goto fallback_getattr;
        }
        _PyTypeCacheResult hit = _PyTypeCache_LookupResult(type, name);
        if (hit.version != 0 &&
            !(PyValue_IsObject(hit.value) &&
              Py_IS_TYPE(PyValue_AsKnownObjectBorrow(hit.value), &PyProperty_Type)))
        {
            goto fallback_getattr;
        }
    }

    bool getattribute = false;
    PyObject *func = _PyAttr_FrameTarget(owner_o, name, &getattribute);
    if (func != NULL &&
        _PyThreadState_HasStackSpace(
            tstate, ((PyCodeObject *)((PyFunctionObject *)func)->func_code)->co_framesize))
    {
        assert(getattribute ==
               (((PyCodeObject *)((PyFunctionObject *)func)->func_code)->co_argcount == 2));
        return (_PyStatusValue){1, PyValue_DUP(PyValue_FromObjectBorrow(func))};
    }

fallback_getattr:;
    PyValue val = (_PyValue_GetAttr)(owner, name);
    return (_PyStatusValue){PyValue_IsNull(val) ? -1 : 0, val};
}

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushClaimedFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue owner, PyObject *name, PyValue fn_val)
{
    PyFunctionObject *func =
        (PyFunctionObject *)PyValue_AsKnownObjectBorrow(PyValue_Borrow(fn_val));
    PyCodeObject *code = (PyCodeObject *)func->func_code;
    assert(code->co_argcount == 1 || code->co_argcount == 2);
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(tstate, fn_val, frame);
    pushed->slots[0] = owner;
    if (code->co_argcount == 2) {
        pushed->slots[1] = PyValue_DUP(PyValue_FromObjectBorrow(name));
    }
    return pushed;
}
