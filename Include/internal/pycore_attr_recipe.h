/* Rows of the attribute families' recipes (Python/register_ops/getattr.rop).

   A recipe is evidence for one site's name on one receiver type: the type
   version and the payload that go with it, read together from the site's
   feedback entry.  Under the GIL nothing runs between the read of the recipe
   and its use inside one arm, so the recipe is the live entry. */

#ifndef Py_INTERNAL_ATTR_RECIPE_H
#define Py_INTERNAL_ATTR_RECIPE_H
#ifdef __cplusplus
extern "C" {
#endif

#ifndef Py_BUILD_CORE
#  error "this header requires Py_BUILD_CORE define"
#endif

#include "pycore_feedback.h"    // _PyFbAttr
#include "pycore_dict.h"        // _PyObject_Shape()
#include "pycore_function.h"    // _PyClassMethod_GetFunc()
#include "pycore_moduleobject.h" // PyModuleObject
#include "pycore_ir.h"          // _PyIR_FbBlock()
#include "pycore_descrobject.h"  // _PyGetSet_ValueRead()
#include "pycore_object.h"
#include "pycore_value_ops.h"     // _PyValue_GetAttr()      // _PyObject_ValueSlot()
#include "pycore_rop_metadata.h" // ROP_HANDLER_GetMethod_MethodValues

/* One recipe: the guards of a lookup path with the payload that goes with
   them, copied together from the site's entry or from one of its poly rows.
   A site that is installed or refreshed concurrently cannot show a version
   from one observation and an offset from another. */
typedef struct {
    uint32_t type_version;
    uint32_t aux;               // the owner's shape; a module's keys version; a class's version
    uint32_t offset;            // a slot's byte offset, a dict hint or index, a dict offset
    uint32_t read_kind;         // _Py_FB_READ_*
    uint32_t shape_to;          // a store that adds the attribute: the shape after it
    bool values_layout;         // a method row whose receiver has inline values
    bool managed_dict;          // a hint row: the receiver's type has a managed dict
    _PyValueGuarded class_value;    // the cached method or class value
} _PyAttrRecipe;

static inline bool
_PyAttr_ValidInlineValues(PyObject *o)
{
    assert(Py_TYPE(o)->tp_flags & Py_TPFLAGS_INLINE_VALUES);
    return FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(o)->valid) != 0;
}

/* The evidence rows of the adaptation macros (Python/specialize.c): the
   position of the case the site's receiver stands for among the cases of the
   row, and the recipe when that case has one.  The last case is "none". */
extern int _PyAttr_ClassifyGetAttr(PyValueBorrow owner, _PyInstr *site,
                                   const _PyFbAttr *fb, PyObject *name,
                                   _PyAttrRecipe *recipe);
extern int _PyAttr_ClassifyGetMethod(PyValueBorrow owner, _PyInstr *site,
                                     const _PyFbAttr *fb, PyObject *name,
                                     _PyAttrRecipe *recipe);
extern int _PyAttr_ClassifySetAttr(PyValueBorrow owner, _PyInstr *site,
                                   const _PyFbAttr *fb, PyObject *name,
                                   _PyAttrRecipe *recipe);
extern bool _PyAttr_PolyShapeReady(_PyInstr *site, const _PyFbAttr *fb);
extern bool _PyAttr_PolyMethodReady(_PyInstr *site, const _PyFbAttr *fb);

/* Whether the build guards instance attributes on shapes (obj.ShapesBuilt) */
static inline bool
_PyAttr_ShapesBuilt(void)
{
#ifdef Py_SHAPES
    return true;
#else
    return false;
#endif
}

/* The row of a poly table that records the type version, or -1.  A row
   holds one observation: version, auxiliary word, index and payload. */
static inline int
_PyAttr_PolyRow(const _PyInterpreterFrame *frame, const _PyFbAttr *fb,
                uint32_t version)
{
    if (version == 0 || fb->h.poly == 0) {
        return -1;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PyIR_FbBlock(frame->ir_words), &fb->h);
    for (int i = 0; i < FB_POLY_SIZE; i++) {
        if (poly->type_version[i] == version) {
            return i;
        }
    }
    return -1;
}

/* Poly shape rows: the row of the owner's type, whose shape is the owner's */
static inline bool
_PyAttr_PolyShape(const _PyInterpreterFrame *frame, const _PyFbAttr *fb,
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
    // A shape row is of a type with inline values (fb.ValuesRecipe)
    out->values_layout = true;
    return true;
#else
    (void)frame; (void)fb; (void)o; (void)out;
    return false;
#endif
}

/* Poly method rows: the row of the owner's type.  A row observed on a
   receiver with inline values is shadowed by an instance attribute unless
   the receiver's values are still valid (_PyAttr_ValidReceiver). */
static inline bool
_PyAttr_PolyMethod(const _PyInterpreterFrame *frame, const _PyFbAttr *fb,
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

static inline bool
_PyAttr_InstanceVersion(PyObject *o, _PyAttrRecipe r)
{
    return FT_ATOMIC_LOAD_UINT_RELAXED(Py_TYPE(o)->tp_version_tag) == r.type_version;
}

/* Stores.  The arms guard first, without the lock, so that a word that
   cannot hit leaves early.  The Locked stores below then take the lock the
   old handler took (the owner, or the dictionary for a hinted entry), check
   again what the old handler checked under it, store and unlock; they are
   in Python/ceval.c, where the lock macros are.  They
   return false, having changed nothing and not counted x, when the lock is
   not taken or a check fails; the arm then runs the generic store.  With the
   GIL the lock is always taken and the checks cannot fail. */

/* The owner has no dictionary, its inline values are valid and, under
   shapes, a store that fills a vacant slot has its transition */
static inline bool
_PyAttr_StoreValuesReady(PyObject *o, _PyAttrRecipe r)
{
    assert(Py_TYPE(o)->tp_flags & Py_TPFLAGS_INLINE_VALUES);
    if (_PyObject_GetManagedDict(o) || !_PyAttr_ValidInlineValues(o)) {
        return false;
    }
#ifdef Py_SHAPES
    PyValue *slot = _PyObject_ValueSlot(o, r.offset);
    if (PyValue_IsNull(*slot)) {
        PyDictValues *values = _PyObject_InlineValues(o);
        if (_PyShape_TransitionMissing(Py_TYPE(o), values->shape,
                                       slot - values->values))
        {
            return false;
        }
    }
#else
    (void)r;
#endif
    return true;
}

/* The slot of the hinted entry: the guards of obj.HintStoreReady hold */
static inline PyValue *
_PyAttr_HintedSlot(PyObject *o, _PyAttrRecipe r)
{
    PyDictObject *dict = _PyObject_GetManagedDict(o);
    PyDictUnicodeEntry *ep = DK_UNICODE_ENTRIES(dict->ma_keys) + r.offset;
    return dict->ma_values == NULL ? &ep->me_value : &dict->ma_values->values[r.offset];
}

/* true with the previous owner when the slot was filled; false when it was
   vacant, which adds the attribute: insertion order and shape follow */
static inline bool
_PyAttr_StoreInstanceValue(PyValueBorrow owner, _PyAttrRecipe r, PyValue x,
                           PyValue *old)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyValue *slot = _PyObject_ValueSlot(o, r.offset);
    PyValue previous = _PyValueSlot_Exchange(slot, x);
    if (!PyValue_IsNull(previous)) {
        *old = previous;
        return true;
    }
    PyDictValues *values = _PyObject_InlineValues(o);
    Py_ssize_t index = slot - values->values;
    _PyDictValues_AddToInsertionOrder(values, index);
#ifdef Py_SHAPES
    _PyDictValues_SetShape(values,
        _PyShape_FindTransition(Py_TYPE(o), values->shape, index));
#endif
    return false;
}

/* The shape proves the slot filled */
static inline PyValue
_PyAttr_StoreShapeSlot(PyValueBorrow owner, _PyAttrRecipe r, PyValue x)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    return _PyValueSlot_ExchangeFilled(_PyObject_ValueSlot(o, r.offset), x);
}

/* The shape proves the slot vacant */
static inline void
_PyAttr_StoreShapeAdd(PyValueBorrow owner, _PyAttrRecipe r, PyValue x)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyValue *slot = _PyObject_ValueSlot(o, r.offset);
    _PyValueSlot_Fill(slot, x);
    PyDictValues *values = _PyObject_InlineValues(o);
    _PyDictValues_AddToInsertionOrder(values, slot - values->values);
    _PyDictValues_SetShape(values, (uint8_t)r.shape_to);
}

static inline PyValue
_PyAttr_StoreHinted(PyValueBorrow owner, _PyAttrRecipe r, PyValueBorrow x)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    return _PyValueSlot_ExchangeFilled(_PyAttr_HintedSlot(o, r), PyValue_DUP(x));
}

/* A member slot: true with the previous owner when it held one */
static inline bool
_PyAttr_StoreMemberSlot(PyValueBorrow owner, _PyAttrRecipe r, PyValue x,
                        PyValue *old)
{
    PyObject *o = PyValue_AsKnownObjectBorrow(owner);
    PyValue previous = _PyValueSlot_Exchange(_PyObject_ValueSlot(o, r.offset), x);
    *old = previous;
    return !PyValue_IsNull(previous);
}

/* Free-threaded: a dictionary that another thread owns is read without its
   lock only once it is shared, as its keys are then freed through QSBR */
static inline bool
_PyDict_ReadableUnlocked(PyDictObject *dict)
{
#ifdef Py_GIL_DISABLED
    return _Py_IsOwnedByCurrentThread((PyObject *)dict) || _PyObject_GC_IS_SHARED(dict);
#else
    (void)dict;
    return true;
#endif
}

/* The owner is a class with the recipe's own version, and a metaclass with
   the recipe's version when the nomination required one */
static inline bool
_PyAttr_ClassCurrent(PyObject *o, _PyAttrRecipe r)
{
    if (!PyType_Check(o)) {
        return false;
    }
    assert(r.aux != 0);
    if (FT_ATOMIC_LOAD_UINT_RELAXED(((PyTypeObject *)o)->tp_version_tag) != r.aux) {
        return false;
    }
    return r.type_version == 0
        || FT_ATOMIC_LOAD_UINT_RELAXED(Py_TYPE(o)->tp_version_tag) == r.type_version;
}

/* Whether the build has the global interpreter lock (the constant
 * obj.GilBuilt) */
#ifdef Py_GIL_DISABLED
#  define _PyAttr_GIL_BUILT 0
#else
#  define _PyAttr_GIL_BUILT 1
#endif

/* The function that the recipe's classmethod wraps; NULL (absent) unless it
   is a Python function.  __init__ can replace the wrapped callable without
   invalidating the class version, so the arm reads it on every hit. */
static inline PyValueBorrow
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

static inline bool
_PyValue_BorrowPresent(PyValueBorrow b)
{
    return !PyValue_IsNull(b);
}

#ifdef __cplusplus
}
#endif
/* _PyValue_GetMethod with the receiver made an owner when the callable is
   an unbound method; *self is NULL when the attribute itself was found. */
static inline PyValue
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

static inline void
_PyRop_DiscardMaybe(PyValue z)
{
    PyValue_XCLOSE(z);
}

static inline PyValue
_PyAttr_GetSetRead(_PyAttrRecipe r, PyValueBorrow owner)
{
    PyValueBorrow descr = _PyValueGuarded_LoadObject(r.class_value);
    return (_PyGetSet_ValueRead)(PyValue_AsKnownObjectBorrow(descr), owner);
}

#endif /* !Py_INTERNAL_ATTR_RECIPE_H */
