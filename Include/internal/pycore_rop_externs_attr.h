/*
 * Attribute, super(), and special-method ROP leaf declarations and inline fast
 * helpers backing Python/register_ops/{attrs,getattr,names}.rop.
 *
 * Hinted attribute stores and super() lookups validate shape, exact type, and
 * version invariants before publishing or storing values. Out-of-line slow
 * paths live in Python/rop_externs_attr.c.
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
#include "pycore_interp.h"          // _PyInterpreterState_CallsHooked()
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

PYJIT_EXTERN(bool)
_PyRop_SuperBuiltinReady(PyValueBorrow sup, PyValueBorrow cls);
static inline Py_ALWAYS_INLINE bool
_PyRop_SuperBuiltinReady_inline(PyValueBorrow sup, PyValueBorrow cls)
{
    return _PyRop_IsObject(sup) && _PyRop_IsObject(cls)
        && PyValue_AsKnownObjectBorrow(sup) == (PyObject *)&PySuper_Type
        && PyType_Check(PyValue_AsKnownObjectBorrow(cls));
}
#define _PyRop_SuperBuiltinReady(...) _PyRop_SuperBuiltinReady_inline(__VA_ARGS__)

PYJIT_EXTERN(int)
_PyRop_ClassifySuper(PyValueBorrow sup, PyValueBorrow cls, _PyInstr *site,
                     const _PyFbUnary *fb);
static inline Py_ALWAYS_INLINE int
_PyRop_ClassifySuper_inline(PyValueBorrow sup, PyValueBorrow cls, _PyInstr *site,
                            const _PyFbUnary *fb)
{
    (void)site;
    (void)fb;
    return _PyRop_SuperBuiltinReady_inline(sup, cls) ? 0 : 1;
}
#define _PyRop_ClassifySuper(...) _PyRop_ClassifySuper_inline(__VA_ARGS__)

Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupBuiltin(PyValueBorrow global_super, PyValueBorrow cls,
                          PyValueBorrow self, PyObject *name);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_SuperLookupBuiltinMethod(PyValueBorrow global_super, PyValueBorrow cls,
                                PyValueBorrow self, PyObject *name,
                                PyValue *self_out);
Py_NO_INLINE PyAPI_FUNC(PyValue)
_PyRop_LookupSpecial(PyValueBorrow obj, uint32_t which, PyValue *self);

PYJIT_EXTERN(bool)
_PyRop_ValuesSlotReady(PyObject *o, _PyAttrRecipe r);

PYJIT_EXTERN(void)
_PyRop_MaybeAppendValuesSlot(PyValueBorrow owner, _PyAttrRecipe r, PyValue old);

PYJIT_EXTERN(bool)
_PyRop_StoreHintedLocked(PyValueBorrow owner, PyObject *name,
                         _PyAttrRecipe r, PyValueBorrow x, PyValue *old);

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

PYJIT_EXTERN(bool)
_PyAttr_PolyInstance(_PyInterpreterFrame *frame, const _PyFbAttr *fb,
                     PyObject *o, _PyAttrRecipe *out);

PYJIT_EXTERN(bool)
_PyAttr_FrameReady(PyThreadState *tstate, _PyAttrRecipe r);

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

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushProperty(PyThreadState *tstate, _PyInterpreterFrame *frame,
                     PyValue owner, _PyAttrRecipe r);

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushGetattribute(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue owner, PyObject *name, _PyAttrRecipe r);

PYJIT_EXTERN(bool)
_PyAttr_FrameClaimable(PyThreadState *tstate, PyValueBorrow owner, PyObject *name);

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                  PyValue owner, PyObject *name);

static inline Py_ALWAYS_INLINE bool
_PyAttr_OwnerMayClaimFrame_inline(PyThreadState *tstate,
                                  _PyInterpreterFrame *frame,
                                  PyValueBorrow owner, PyObject *name)
{
    if (!_PyRop_IsObject(owner) || IS_PEP523_HOOKED(tstate) ||
        !_PyRop_RecursionBudget(tstate, frame) ||
        _PyInterpreterState_CallsHooked(tstate->interp))
    {
        return false;
    }
    PyTypeObject *type = Py_TYPE(PyValue_AsKnownObjectBorrow(owner));
    uint8_t attr_flags = FT_ATOMIC_LOAD_UINT8(type->_tp_attr_flags);
    if (attr_flags & _Py_TPATTR_NO_FRAME_TARGET) {
        return false;
    }
    if ((attr_flags & _Py_TPATTR_PROP_BLOOM) && PyUnicode_CheckExact(name)) {
        Py_hash_t hash = PyUnstable_Unicode_GET_CACHED_HASH(name);
        if (hash != -1 &&
            (FT_ATOMIC_LOAD_UINT32_RELAXED(type->_tp_prop_bloom) &
             _PyType_PropBloomBit(hash)) == 0)
        {
            return false;
        }
    }
    return true;
}

PYJIT_EXTERN(bool)
_PyAttr_MayClaimFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                      const _PyFbAttr *fb, PyValueBorrow owner, PyObject *name);
static inline Py_ALWAYS_INLINE bool
_PyAttr_MayClaimFrame_inline(PyThreadState *tstate, _PyInterpreterFrame *frame,
                             const _PyFbAttr *fb, PyValueBorrow owner,
                             PyObject *name)
{
    /* Only claim a property or __getattribute__ frame in place when this site
     * holds a live Property/GetattributeOverridden recipe (type_version != 0,
     * read_kind == 0, func_version > 1, non-null cached exact PyFunctionObject)
     * whose type_version and func_version BOTH match the current receiver and
     * callee.  Cold sites, shape/instance/slot/non-descriptor recipes,
     * polymorphic misses, __code__ swaps, and de-specialized sites route
     * straight to _PyValue_GetAttr so AttributeError.name/.obj context is
     * preserved, matching upstream LOAD_ATTR. */
    uint32_t tv = fb->type_version;
    uint32_t want_fv = fb->func_version;
    if (tv == 0 || fb->read_kind != 0 || want_fv <= 1) {
        return false;
    }
    if (!_PyRop_IsObject(owner)) {
        return false;
    }
    PyTypeObject *type = Py_TYPE(PyValue_AsKnownObjectBorrow(owner));
    if (FT_ATOMIC_LOAD_UINT32_RELAXED(type->tp_version_tag) != tv) {
        return false;
    }
    PyValueBorrow cached = _PyValueGuarded_Load(fb->class_value);
    if (!_PyRop_IsObject(cached)) {
        return false;
    }
    PyObject *cached_o = PyValue_AsKnownObjectBorrow(cached);
    if (!Py_IS_TYPE(cached_o, &PyFunction_Type) ||
        ((PyFunctionObject *)cached_o)->func_version != want_fv)
    {
        return false;
    }
    return _PyAttr_OwnerMayClaimFrame_inline(tstate, frame, owner, name);
}
#define _PyAttr_MayClaimFrame(...) _PyAttr_MayClaimFrame_inline(__VA_ARGS__)

PYJIT_EXTERN(_PyStatusValue)
_PyAttr_GetAttrOrFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                       PyValueBorrow owner, PyObject *name);

PYJIT_EXTERN(_PyInterpreterFrame *)
_PyAttr_PushClaimedFrame(PyThreadState *tstate, _PyInterpreterFrame *frame,
                         PyValue owner, PyObject *name, PyValue fn_val);

#ifdef __cplusplus
}
#endif
#endif /* !Py_INTERNAL_ROP_EXTERNS_ATTR_H */
