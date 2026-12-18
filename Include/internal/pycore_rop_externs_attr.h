/*
 * Owns attribute, super, and special-method ROP leaf declarations and inline helpers.
 * Layer 1 — runtime leaf interface backing attrs.rop, getattr.rop, and names.rop.
 * Invariant — hinted stores and super lookups validate shape/type invariants before publishing values.
 * Excludes out-of-line implementations, which live in Python/rop_externs_attr.c.
 */

#ifndef Py_INTERNAL_ROP_EXTERNS_ATTR_H
#define Py_INTERNAL_ROP_EXTERNS_ATTR_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_attr_recipe.h"     // _PyAttrRecipe
#include "pycore_dict.h"            // _PyObject_GetManagedDict()
#include "pycore_feedback.h"        // _PyFbUnary, _PyFbAttr
#include "pycore_frame.h"           // _PyInterpreterFrame
#include "pycore_function.h"        // PyFunctionObject
#include "pycore_gc.h"              // _PyObject_GC_IS_TRACKED(), _PyObject_GC_TRACK()
#include "pycore_interpframe.h"     // _PyFrame_PushUnchecked()
#include "pycore_ir.h"              // _PyInstr, _PyIR_FbBlock()
#include "pycore_pyatomic_ft_wrappers.h" // FT_ATOMIC_*
#include "pycore_rop_externs_frame.h" // LOCK_OBJECT(), IS_PEP523_HOOKED()
#include "pycore_rop_macros.h"      // _PyRop_RecursionBudget()
#include "pycore_rop_metadata.h"    // ROP_HANDLER_*
#include "pycore_rop_rows.h"        // _PyRop_IsObject()
#include "pycore_typeobject.h"      // _Py_TPATTR_*, _PyType_PropBloomBit()
#include "pycore_value.h"           // PyValue, PyValueBorrow

#include <stdbool.h>

/* attrs.rop */
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_SetAttr(PyValueBorrow owner, PyObject *name, PyValueBorrow value);
Py_NO_INLINE PyAPI_FUNC(int)
_PyRop_DelAttr(PyValueBorrow owner, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookup(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   PyValueBorrow global_super, PyValueBorrow cls,
                   PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                           PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls,
                           PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   PyValueBorrow global_super, PyValueBorrow cls,
                                   PyValueBorrow self, PyObject *name);

static inline bool
_PyRop_SuperBuiltinReady(PyValueBorrow sup, PyValueBorrow cls)
{
    return _PyRop_IsObject(sup) && _PyRop_IsObject(cls)
        && PyValue_AsKnownObjectBorrow(sup) == (PyObject *)&PySuper_Type
        && PyType_Check(PyValue_AsKnownObjectBorrow(cls));
}

static inline int
_PyRop_ClassifySuper(PyValueBorrow sup, PyValueBorrow cls, _PyInstr *site,
                     const _PyFbUnary *fb)
{
    (void)site;
    (void)fb;
    return _PyRop_SuperBuiltinReady(sup, cls) ? 0 : 1;
}

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupBuiltin(PyValueBorrow global_super, PyValueBorrow cls,
                          PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupBuiltinMethod(PyValueBorrow global_super, PyValueBorrow cls,
                                PyValueBorrow self, PyObject *name,
                                PyValue *self_out);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_LookupSpecial(PyValueBorrow obj, uint32_t which, PyValue *self);

static inline bool
_PyRop_ValuesSlotReady(PyObject *o, _PyAttrRecipe r)
{
    if (!PyValue_IsNull(*_PyObject_ValueSlot(o, r.offset))) {
        return true;
    }
    return !_PyAttr_ShapeTransitionMissing(o, r);
}

static inline void
_PyRop_MaybeAppendValuesSlot(PyValueBorrow owner, _PyAttrRecipe r, PyValue old)
{
    if (PyValue_IsNull(old)) {
        _PyAttr_AppendValuesSlot(owner, r);
    }
}

static inline bool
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

PyAPI_FUNC(PyValue)
_PyRop_SuperMethod(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                   PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                   PyObject *attr_name, PyValue *self);
PyAPI_FUNC(PyValue)
_PyRop_SuperMethodObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                           PyObject *attr_name, PyValue *self);
PyAPI_FUNC(PyValue)
_PyRop_SuperMethodExplicit(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                           PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                           PyObject *attr_name, PyValue *self);
PyAPI_FUNC(PyValue)
_PyRop_SuperMethodExplicitObserved(PyThreadState *tstate, _PyInterpreterFrame *frame, _PyInstr *site,
                                   PyValueBorrow global_super, PyValueBorrow cls, PyValueBorrow self_in,
                                   PyObject *attr_name, PyValue *self);

/* getattr.rop */
PyAPI_FUNC(bool) _PyAttr_PolyInstanceReady(_PyInstr *site, const _PyFbAttr *fb);

static inline bool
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

static inline bool
_PyAttr_FrameReady(PyThreadState *tstate, _PyAttrRecipe r)
{
    PyFunctionObject *func = (PyFunctionObject *)PyValue_AsKnownObjectBorrow(
        _PyValueGuarded_LoadObject(r.class_value));
    return func->func_version == r.aux &&
        _PyThreadState_HasStackSpace(
            tstate, ((PyCodeObject *)func->func_code)->co_framesize);
}

static inline _PyInterpreterFrame *
_PyAttr_PushFunction(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue owner, PyObject *func, PyObject *name)
{
    _PyInterpreterFrame *pushed = _PyFrame_PushUnchecked(
        tstate, PyValue_DUP(PyValue_FromObjectBorrow(func)), frame);
    pushed->slots[0] = owner;
    if (name != NULL) {
        pushed->slots[1] = PyValue_DUP(PyValue_FromObjectBorrow(name));
    }
    return pushed;
}

static inline _PyInterpreterFrame *
_PyAttr_PushProperty(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue owner, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        NULL);
}

static inline _PyInterpreterFrame *
_PyAttr_PushGetattribute(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue owner, PyObject *name, _PyAttrRecipe r)
{
    return _PyAttr_PushFunction(
        tstate, frame, owner,
        PyValue_AsKnownObjectBorrow(_PyValueGuarded_LoadObject(r.class_value)),
        name);
}

static inline bool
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

static inline _PyInterpreterFrame *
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

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_EXTERNS_ATTR_H */
