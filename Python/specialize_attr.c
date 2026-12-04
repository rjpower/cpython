/* Attribute, shape, poly-method, descriptor, and global specialization. */

#include "specialize_internal.h"


/* The attribute specializer is the analysis behind the evidence rows of
 * GetAttr and GetMethod (classify_getattr and classify_getmethod,
 * Python/register_ops/getattr.rop).  It fills the site's entry and reports
 * the kind of access it found; the row answers with a case, and the
 * adaptation macro installs the arm it chooses. */
typedef enum {
    ATTR_NONE = 0,
    ATTR_INSTANCE_VALUE,
    ATTR_SHAPE,
    ATTR_MODULE,
    ATTR_WITH_HINT,
    ATTR_SLOT,
    ATTR_SLOT_POINTER,
    ATTR_CLASS,
    ATTR_CLASS_WITH_METACLASS_CHECK,
    ATTR_CLASSMETHOD,
    ATTR_NONDESCRIPTOR_WITH_VALUES,
    ATTR_NONDESCRIPTOR_NO_DICT,
    ATTR_GETSET,
    ATTR_PROPERTY,
    ATTR_GETATTRIBUTE_OVERRIDDEN,
    ATTR_METHOD_WITH_VALUES,
    ATTR_METHOD_NO_DICT,
    ATTR_METHOD_LAZY_DICT,
    ATTR_STORE_INSTANCE_VALUE,
    ATTR_STORE_SLOT,
    ATTR_STORE_HINT,
    ATTR_STORE_SHAPE,
    ATTR_STORE_SHAPE_ADD,
    ATTR_KIND_LIMIT,
} attr_kind;

/* Kinds share an int with opcodes in the helpers that LOAD_ATTR and STORE_ATTR
 * have in common: they start above every opcode and arm handler. */
#define ATTR_KIND_BASE 0x1000
#define ATTR_KIND(K) (ATTR_KIND_BASE + (K))

typedef struct {
    int kind;           // the attr_kind the specializer found, or 0
} attr_nomination;

/* The classification under way on this thread.  Subinterpreters with
 * their own GIL classify concurrently, so it is per thread. */
static _Py_thread_local attr_nomination *attr_collect;

/* Report the access found for the site: the form of specialized_opcode
 * (which is a store opcode or an attr kind). */
static inline void
specialize_handler(_PyInstr *instr, int specialized_opcode, int handler)
{
    assert(!PyErr_Occurred());
    if (specialized_opcode >= ATTR_KIND_BASE) {
        assert(attr_collect != NULL);
        attr_collect->kind = handler - ATTR_KIND_BASE;
        return;
    }
    _PyFbHeader *h = instr_fb(instr);
    if (h != NULL && !is_shared_entry(h)) {
        int to = _PySpec_TowardGeneric(instr, h, handler);
        if (to != handler) {
            // The entry is megamorphic and its counter unreachable
            set_opcode(instr, to);
            return;
        }
    }
    if (!set_opcode(instr, handler)) {
        FAMILY_STAT_INC(_PyIR_HandlerFamily[handler], failure);
        SPECIALIZATION_FAIL(_PyIR_HandlerFamily[handler],
                            SPEC_FAIL_OTHER);
        return;
    }
    FAMILY_STAT_INC(_PyIR_HandlerFamily[handler], success);
    if (h == NULL) {
        // RESUME specialises without an entry
        return;
    }
    assert(!is_shared_entry(h));
    set_counter(h, adaptive_counter_cooldown());
    _PySpec_FbRecord(instr, h, handler);
}

static inline void
specialize(_PyInstr *instr, int specialized_opcode)
{
    specialize_handler(instr, specialized_opcode, specialized_opcode);
}

static inline void
unspecialize(_PyInstr *instr)
{
    assert(!PyErr_Occurred());
    if (attr_collect != NULL) {
        // The row reports the failure; the macro backs off
        return;
    }
    FAMILY_STAT_INC(instr_family(instr), failure);
    // For BINARY_OP, the handler of the operation
    _PyInterpreterFrame *frame = current_frame();
    int generic = _PyCode_InstrHandler(_PyFrame_GetCode(frame),
                                       _PyFrame_InstrOffset(frame, instr));
    if (!set_opcode(instr, generic)) {
        SPECIALIZATION_FAIL(instr_family(instr), SPEC_FAIL_OTHER);
        return;
    }
    _PyFbHeader *h = instr_fb(instr);
    if (h != NULL) {
        assert(!is_shared_entry(h));
        set_counter(h, adaptive_counter_backoff(load_counter(h)));
    }
}

#ifdef Py_GIL_DISABLED
static void
maybe_enable_deferred_ref_count(PyObject *op)
{
    if (!_Py_IsOwnedByCurrentThread(op) && _PyObject_GC_IS_TRACKED(op)) {
        // For module level variables that are heavily used from multiple
        // threads, deferred reference counting provides good scaling
        // benefits.  The downside is that the object will only be deallocated
        // by a GC run.
        PyUnstable_Object_EnableDeferredRefcount(op);
    }
}
#endif


static int
specialize_module_load_attr_lock_held(PyDictObject *dict, _PyInstr *instr, PyObject *name)
{
    _PyFbAttr *fb = instr_entry(instr);
    if (dict->ma_keys->dk_kind != DICT_KEYS_UNICODE) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_NON_STRING);
        return -1;
    }
    PyValue value = PyValue_NULL;
    Py_ssize_t index = _PyDict_LookupIndexAndOwnedValue(dict, name, &value);
    if (PyValue_IsObject(value) &&
        PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(value))) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_MODULE_LAZY_VALUE);
        goto fail;
    }
    assert(index != DKIX_ERROR);
    if (index == DKIX_EMPTY) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_MODULE_ATTR_NOT_FOUND);
        goto fail;
    }
    uint32_t keys_version = _PyDict_GetKeysVersionForCurrentState(
            _PyInterpreterState_GET(), dict);
    if (keys_version == 0) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_VERSIONS);
        goto fail;
    }
    fb->dict_version = keys_version;
    fb->index = (uint32_t)index;
    specialize(instr, ATTR_KIND(ATTR_MODULE));
    PyValue_XCLOSE(value);
    return 0;
fail:
    PyValue_XCLOSE(value);
    return -1;
}

static int
specialize_module_load_attr(
    PyObject *owner, _PyInstr *instr, PyObject *name)
{
    PyModuleObject *m = (PyModuleObject *)owner;
    assert((Py_TYPE(owner)->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0);
    PyDictObject *dict = (PyDictObject *)m->md_dict;
    if (dict == NULL) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_NO_DICT);
        return -1;
    }
    int result;
    Py_BEGIN_CRITICAL_SECTION(dict);
    result = specialize_module_load_attr_lock_held(dict, instr, name);
    Py_END_CRITICAL_SECTION();
    return result;
}

/* Attribute specialization */

typedef enum {
    OVERRIDING, /* Is an overriding descriptor, and will remain so. */
    METHOD, /* Attribute has Py_TPFLAGS_METHOD_DESCRIPTOR set */
    PROPERTY, /* Is a property */
    OBJECT_SLOT, /* Is a strong VALUE_EX slot descriptor */
    POINTER_SLOT, /* Is a descriptor of a PyObject * field (_Py_T_OBJECT) */
    OTHER_SLOT, /* Is a slot descriptor of another type */
    NON_OVERRIDING, /* Is another non-overriding descriptor, and is an instance of an immutable class*/
    BUILTIN_CLASSMETHOD, /* Builtin methods with METH_CLASS */
    PYTHON_CLASSMETHOD, /* Python classmethod(func) object */
    NON_DESCRIPTOR, /* Is not a descriptor, and is an instance of an immutable class */
    INLINE_VALUE, /* Canonical class scalar: no object descriptor protocol. */
    MUTABLE,   /* Instance of a mutable class; might, or might not, be a descriptor */
    ABSENT, /* Attribute is not present on the class */
    DUNDER_CLASS, /* __class__ attribute */
    GETSET_OVERRIDDEN, /* __getattribute__ or __setattr__ has been overridden */
    GETATTRIBUTE_IS_PYTHON_FUNCTION  /* Descriptor requires calling a Python __getattribute__ */
} DescriptorClassification;


static DescriptorClassification
classify_descriptor(PyValue value, bool has_getattr)
{
    if (PyValue_IsNull(value)) {
        return ABSENT;
    }
    if (!PyValue_IsObject(value)) {
        return INLINE_VALUE;
    }
    PyObject *descriptor = PyValue_AsKnownObjectBorrow(value);
    PyTypeObject *desc_cls = Py_TYPE(descriptor);
    if (!(desc_cls->tp_flags & Py_TPFLAGS_IMMUTABLETYPE)) {
        return MUTABLE;
    }
    if (desc_cls->tp_descr_set) {
        if (desc_cls == &PyMemberDescr_Type) {
            PyMemberDescrObject *member = (PyMemberDescrObject *)descriptor;
            struct PyMemberDef *dmem = member->d_member;
            if (dmem->type == _Py_T_VALUE_EX) {
                return OBJECT_SLOT;
            }
            if (dmem->type == _Py_T_OBJECT) {
                return POINTER_SLOT;
            }
            return OTHER_SLOT;
        }
        if (desc_cls == &PyProperty_Type) {
            /* We can't detect at runtime whether an attribute exists
               with property. So that means we may have to call
               __getattr__. */
            return has_getattr ? GETSET_OVERRIDDEN : PROPERTY;
        }
        return OVERRIDING;
    }
    if (desc_cls->tp_descr_get) {
        if (desc_cls->tp_flags & Py_TPFLAGS_METHOD_DESCRIPTOR) {
            return METHOD;
        }
        if (Py_IS_TYPE(descriptor, &PyClassMethodDescr_Type)) {
            return BUILTIN_CLASSMETHOD;
        }
        if (Py_IS_TYPE(descriptor, &PyClassMethod_Type)) {
            return PYTHON_CLASSMETHOD;
        }
        return NON_OVERRIDING;
    }
    return NON_DESCRIPTOR;
}

static bool
descriptor_is_class(PyValue descriptor, PyObject *name)
{
    if (PyUnicode_CompareWithASCIIString(name, "__class__") != 0) {
        return false;
    }
    PyValue base = PyValue_NULL;
    unsigned int version;
    int eligible = _PyType_TryLookupValueNoAlloc(&PyBaseObject_Type, name, &base, &version);
    bool same = eligible == 1 && PyValue_Is(descriptor, base);
    PyValue_XCLOSE(base);
    return same;
}

static DescriptorClassification
analyze_descriptor_load(PyTypeObject *type, PyObject *name,
                        PyValue *descr, unsigned int *tp_version)
{
    bool has_getattr = false;
    unsigned int ga_version = 0;
    getattrofunc slot = type->tp_getattro;
    if (slot == _Py_slot_tp_getattr_hook || slot == _Py_slot_tp_getattro) {
        PyValue getattribute = PyValue_NULL, getattr = PyValue_NULL;
        if (_PyType_TryLookupValueNoAlloc(type, &_Py_ID(__getattribute__),
                                        &getattribute, &ga_version) != 1 ||
            _PyType_TryLookupValueNoAlloc(type, &_Py_ID(__getattr__),
                                        &getattr, tp_version) != 1) {
            PyValue_XCLOSE(getattribute);
            PyValue_XCLOSE(getattr);
            return GETSET_OVERRIDDEN;
        }
        has_getattr = !PyValue_IsNull(getattr);
        PyValue_XCLOSE(getattr);
        bool custom = !PyValue_IsNull(getattribute) &&
            (!PyValue_IsObject(getattribute) ||
             PyValue_AsKnownObjectBorrow(getattribute) !=
                _PyInterpreterState_GET()->callable_cache.object__getattribute__);
        if (custom) {
            *tp_version = ga_version;
            if (!has_getattr && PyValue_IsObject(getattribute) &&
                PyFunction_Check(PyValue_AsKnownObjectBorrow(getattribute))) {
                *descr = getattribute;
                return GETATTRIBUTE_IS_PYTHON_FUNCTION;
            }
            PyValue_XCLOSE(getattribute);
            return GETSET_OVERRIDDEN;
        }
        PyValue_XCLOSE(getattribute);
    }
    else if (_PyType_VALUE_SLOT(type, getattro)
             != _PyObject_GenericGetAttrValue) {
        return GETSET_OVERRIDDEN;
    }
    if (_PyType_TryLookupValueNoAlloc(type, name, descr, tp_version) != 1) {
        return GETSET_OVERRIDDEN;
    }
    if (ga_version != 0) {
        *tp_version = ga_version;
    }
    if (descriptor_is_class(*descr, name)) {
        return DUNDER_CLASS;
    }
    return classify_descriptor(*descr, has_getattr);
}

static DescriptorClassification
analyze_descriptor_store(PyTypeObject *type, PyObject *name,
                         PyValue *descr, unsigned int *tp_version)
{
    if (_PyType_VALUE_SLOT(type, setattro) != _PyObject_GenericSetAttrValue ||
        _PyType_TryLookupValueNoAlloc(type, name, descr, tp_version) != 1) {
        return GETSET_OVERRIDDEN;
    }
    if (descriptor_is_class(*descr, name)) {
        return DUNDER_CLASS;
    }
    return classify_descriptor(*descr, false);
}

#ifdef Py_SHAPES
/* Whether the site specialised for another shape of the same type before,
 * which the poly table that _PySpec_FbBegin() filled records. */
static bool
fb_saw_other_shape(_PyInstr *instr, unsigned int tp_version, uint8_t shape)
{
    _PyFbHeader *h = instr_fb(instr);
    if (h->poly == 0) {
        return false;
    }
    _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(instr), h);
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        int opcode = poly->handler[i];
        if (poly->type_version[i] != tp_version) {
            continue;
        }
        if ((opcode == ROP_HANDLER_GetAttr_Shape ||
             opcode == ROP_HANDLER_AttrWrite_Shape ||
             opcode == ROP_HANDLER_AttrWrite_ShapeAdd) &&
            poly->aux[i] != shape)
        {
            return true;
        }
        if (opcode == ROP_HANDLER_GetAttr_Instance ||
            opcode == ROP_HANDLER_AttrWrite_Instance)
        {
            return true;
        }
    }
    return false;
}

/* Fill in the shape fields of FB for an access to slot INDEX of OWNER, and
 * return the shape opcode to use, or 0 if OWNER has no shape or, for a load,
 * lacks the slot.  A site that sees several shapes of one type, as with
 * attributes that only some instances set, keeps to the instance value
 * handlers, which check presence instead of the shape. */
static int
specialize_shape_access(PyObject *owner, _PyInstr *instr, _PyFbAttr *fb,
                        PyTypeObject *type, unsigned int tp_version,
                        Py_ssize_t index, int family)
{
    PyDictValues *values = _PyObject_InlineValues(owner);
    uint8_t shape = values->shape;
    if (shape == _Py_SHAPE_NONE || fb_saw_other_shape(instr, tp_version, shape)) {
        return 0;
    }
    int opcode;
    if (_PyShape_HasSlot(type, shape, index)) {
        opcode = ATTR_KIND(family == IR_FAMILY_GetAttr ? ATTR_SHAPE : ATTR_STORE_SHAPE);
        if (family == IR_FAMILY_GetAttr) {
            fb->read_kind = _Py_FB_READ_SHAPE;
        }
    }
    else if (family == IR_FAMILY_GetAttr) {
        return 0;
    }
    else {
        uint8_t shape_to = _PyShape_FindTransition(type, shape, index);
        if (shape_to == _Py_SHAPE_NONE) {
            return 0;
        }
        fb->shape_to = shape_to;
        opcode = ATTR_KIND(ATTR_STORE_SHAPE_ADD);
    }
    fb->shape = shape;
    return opcode;
}
#endif

static int
specialize_dict_access_inline(
    PyObject *owner, _PyInstr *instr, PyTypeObject *type,
    PyObject *name, unsigned int tp_version,
    int family, int values_op)
{
    _PyFbAttr *fb = instr_entry(instr);
    PyDictKeysObject *keys = ((PyHeapTypeObject *)type)->ht_cached_keys;
    assert(PyUnicode_CheckExact(name));
    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(owner);
    Py_ssize_t index = _PyDictKeys_StringLookupSplit(keys, name);
    assert (index != DKIX_ERROR);
    if (index == DKIX_EMPTY) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_ATTR_NOT_IN_KEYS);
        return 0;
    }
    assert(index >= 0);
    // Once a dict exists, its lock (not the owner's) guards the values, so
    // they may be invalidated concurrently. The instruction rechecks them.
    assert(_PyObject_GetManagedDict(owner) != NULL ||
           _PyObject_InlineValues(owner)->valid);
    char *value_addr = (char *)&_PyObject_InlineValues(owner)->values[index];
    fb->offset = (uint32_t)(value_addr - (char *)owner);
    fb->type_version = tp_version;
#ifdef Py_SHAPES
    int shape_op = specialize_shape_access(owner, instr, fb, type, tp_version,
                                           index, family);
    if (shape_op != 0) {
        specialize(instr, shape_op);
        return 1;
    }
#endif
    specialize(instr, values_op);
    return 1;
}

static int
specialize_dict_access_hint(
    PyDictObject *dict, _PyInstr *instr, PyTypeObject *type,
    PyObject *name, unsigned int tp_version,
    int family, int hint_op)
{
    _PyFbAttr *fb = instr_entry(instr);

    _Py_CRITICAL_SECTION_ASSERT_OBJECT_LOCKED(dict);

    // We found an instance with a __dict__.
    // STORE_ATTR_WITH_HINT can write the values of a split table, such as a
    // materialized dict that shares the inline values; ATTR_KIND(ATTR_WITH_HINT)
    // reads combined tables only.
    if (family == IR_FAMILY_GetAttr && _PyDict_HasSplitTable(dict)) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_ATTR_SPLIT_DICT);
        return 0;
    }
    /* The executing hint cannot use a general-key table. Declining here
     * also keeps metadata lookup native and nonescaping before cache writes. */
    if (dict->ma_keys->dk_kind == DICT_KEYS_GENERAL) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_ATTR_NON_STRING);
        return 0;
    }
    PyValue value = PyValue_NULL;
    Py_ssize_t index = _PyDict_LookupIndexAndOwnedValue(dict, name, &value);
    if (PyValue_IsNull(value) && index >= 0) {
        // A split table's shared keys can hold names this dict lacks.
        index = DKIX_EMPTY;
    }
    PyValue_XCLOSE(value);
    if (index < 0) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_ATTR_NOT_IN_DICT);
        return 0;
    }
    fb->hint = (uint32_t)index;
    fb->type_version = tp_version;
    specialize(instr, hint_op);
    return 1;
}


static int
specialize_dict_access(
    PyObject *owner, _PyInstr *instr, PyTypeObject *type,
    DescriptorClassification kind, PyObject *name, unsigned int tp_version,
    int family, int values_op, int hint_op)
{
    assert(kind == NON_OVERRIDING || kind == NON_DESCRIPTOR || kind == ABSENT ||
        kind == BUILTIN_CLASSMETHOD || kind == PYTHON_CLASSMETHOD ||
        kind == METHOD || kind == INLINE_VALUE);
    // No descriptor, or non overriding.
    if ((type->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0) {
        SPECIALIZATION_FAIL(family, SPEC_FAIL_ATTR_NOT_MANAGED_DICT);
        return 0;
    }
    if (type->tp_flags & Py_TPFLAGS_INLINE_VALUES &&
        FT_ATOMIC_LOAD_UINT8(_PyObject_InlineValues(owner)->valid) &&
        !(family == IR_FAMILY_AttrWrite && _PyObject_GetManagedDict(owner) != NULL))
    {
        int res;
        Py_BEGIN_CRITICAL_SECTION(owner);
        PyDictObject *dict = _PyObject_GetManagedDict(owner);
        // A materialized dict shares the inline values, so loads can still
        // read them directly. Stores must go through the dict.
        if (dict == NULL || family == IR_FAMILY_GetAttr) {
            res = specialize_dict_access_inline(owner, instr, type, name,
                                                tp_version, family, values_op);
        }
        else {
            // lost race and dict was created, fail specialization
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_OTHER);
            res = 0;
        }
        Py_END_CRITICAL_SECTION();
        return res;
    }
    else {
        PyDictObject *dict = _PyObject_GetManagedDict(owner);
        if (dict == NULL || !PyDict_CheckExact(dict)) {
            SPECIALIZATION_FAIL(family, SPEC_FAIL_NO_DICT);
            return 0;
        }
        int res;
        Py_BEGIN_CRITICAL_SECTION(dict);
        // materialized managed dict
        res = specialize_dict_access_hint(dict, instr, type, name,
                                          tp_version, family, hint_op);
        Py_END_CRITICAL_SECTION();
        return res;
    }
}

static int
specialize_attr_loadclassattr(PyObject *owner, _PyInstr *instr,
                              PyObject *name, PyValueBorrow descriptor,
                              unsigned int tp_version,
                              DescriptorClassification kind, bool is_method,
                              uint32_t shared_keys_version);
static int specialize_class_load_attr(PyObject* owner, _PyInstr *instr, PyObject* name,
                                      bool method);

/* Returns true if instances of obj's class are
 * likely to have `name` in their __dict__.
 * For objects with inline values, we check in the shared keys.
 * For other objects, we check their actual dictionary.
 */
static bool
instance_has_key(PyObject *obj, PyObject *name, uint32_t *shared_keys_version)
{
    PyTypeObject *cls = Py_TYPE(obj);
    if ((cls->tp_flags & Py_TPFLAGS_MANAGED_DICT) == 0) {
        return false;
    }
    if (cls->tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        PyDictKeysObject *keys = ((PyHeapTypeObject *)cls)->ht_cached_keys;
        Py_ssize_t index =
            _PyDictKeys_StringLookupAndVersion(keys, name, shared_keys_version);
        return index >= 0;
    }
    PyDictObject *dict = _PyObject_GetManagedDict(obj);
    if (dict == NULL || !PyDict_CheckExact(dict)) {
        return false;
    }
    bool result;
    Py_BEGIN_CRITICAL_SECTION(dict);
    if (dict->ma_values) {
        result = false;
    }
    else if (dict->ma_keys->dk_kind == DICT_KEYS_UNICODE) {
        result = (_PyDict_LookupIndex(dict, name) >= 0);
    }
    else {
        result = false;
    }
    Py_END_CRITICAL_SECTION();
    return result;
}

/* ATTR_KIND(ATTR_GETSET): the descriptor is a getset with a value getter, which
 * the handler calls directly. The type version guard proves that the lookup
 * still finds this descriptor, and that the owner is an instance of the type
 * it applies to, which is checked here. */
static bool
specialize_value_getset(PyObject *owner, _PyInstr *instr, PyObject *descr,
                        unsigned int tp_version)
{
    if (descr == NULL || !Py_IS_TYPE(descr, &PyGetSetDescr_Type)) {
        return false;
    }
    PyGetSetDescrObject *getset = (PyGetSetDescrObject *)descr;
    if (getset->d_value == NULL ||
        !PyObject_TypeCheck(owner, getset->d_common.d_type)) {
        return false;
    }
    #ifdef Py_GIL_DISABLED
    if (!_PyObject_HasDeferredRefcount(descr)) {
        return false;
    }
    #endif
    _PyFbAttr *fb = instr_entry(instr);
    fb->type_version = tp_version;
    fb->class_value = _PyValueGuarded_FromBorrow(PyValue_FromObjectBorrow(descr));
    specialize(instr, ATTR_KIND(ATTR_GETSET));
    return true;
}

static int
do_specialize_instance_load_attr(PyObject* owner, _PyInstr *instr, PyObject* name,
                                 bool method, bool shadowed, uint32_t shared_keys_version,
                                 DescriptorClassification kind, PyValue descriptor, unsigned int tp_version)
{
    PyObject *descr = PyValue_IsObject(descriptor) ? PyValue_AsKnownObjectBorrow(descriptor) : NULL;
    _PyFbAttr *fb = instr_entry(instr);
    PyTypeObject *type = Py_TYPE(owner);
    if (tp_version == 0) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_VERSIONS);
        return -1;
    }
    switch(kind) {
        case OVERRIDING:
            if (specialize_value_getset(owner, instr, descr, tp_version)) {
                return 0;
            }
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR);
            return -1;
        case METHOD:
        {
            if (shadowed) {
                goto try_instance;
            }
            if (method) {
                if (specialize_attr_loadclassattr(owner, instr, name,
                                                  PyValue_Borrow(descriptor),
                                                  tp_version, kind, true,
                                                  shared_keys_version)) {
                    return 0;
                }
                else {
                    return -1;
                }
            }
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_METHOD);
            return -1;
        }
        case PROPERTY:
        {
            assert(Py_TYPE(descr) == &PyProperty_Type);
            PyValue fget = ((_PyPropertyObject *)descr)->prop_get;
            if (PyValue_IsNull(fget) || !PyValue_IsObject(fget)) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_EXPECTED_ERROR);
                return -1;
            }
            PyObject *fget_obj = PyValue_AsKnownObjectBorrow(fget);
            if (!Py_IS_TYPE(fget_obj, &PyFunction_Type)) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_PROPERTY_NOT_PY_FUNCTION);
                return -1;
            }
            if (!_PySpec_FunctionCheckArgs(fget_obj, 1, IR_FAMILY_GetAttr)) {
                return -1;
            }
            if (method) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_METHOD);
                return -1;
            }
            /* Don't specialize if PEP 523 is active */
            if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET())) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OTHER);
                return -1;
            }
            #ifdef Py_GIL_DISABLED
            if (!_PyObject_HasDeferredRefcount(fget_obj)) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED);
                return -1;
            }
            #endif
            uint32_t func_version = _PySpec_FunctionGetVersion(fget_obj, IR_FAMILY_GetAttr);
            if (func_version == 0) {
                return -1;
            }
            fb->type_version = tp_version;
            fb->func_version = func_version;
            fb->class_value = _PyValueGuarded_FromBorrow(PyValue_FromObjectBorrow(fget_obj));
            specialize(instr, ATTR_KIND(ATTR_PROPERTY));
            return 0;
        }
        case OBJECT_SLOT:
        case POINTER_SLOT:
        {
            PyMemberDescrObject *member = (PyMemberDescrObject *)descr;
            struct PyMemberDef *dmem = member->d_member;
            Py_ssize_t offset = dmem->offset;
            if (!PyObject_TypeCheck(owner, member->d_common.d_type)) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_EXPECTED_ERROR);
                return -1;
            }
            if (dmem->flags & _Py_AFTER_ITEMS) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_SLOT_AFTER_ITEMS);
                return -1;
            }
            if (dmem->flags & Py_AUDIT_READ) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_AUDITED_SLOT);
                return -1;
            }
            if (offset != (uint32_t)offset) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_RANGE);
                return -1;
            }
            assert(offset > 0);
            fb->index = (uint32_t)offset;
            fb->type_version = tp_version;
            if (kind == OBJECT_SLOT) {
                assert(dmem->type == _Py_T_VALUE_EX);
                specialize(instr, ATTR_KIND(ATTR_SLOT));
            }
            else {
                assert(dmem->type == _Py_T_OBJECT);
                specialize(instr, ATTR_KIND(ATTR_SLOT_POINTER));
            }
            return 0;
        }
        case DUNDER_CLASS:
            /* ob_type is a PyObject * field of every object: the same read,
             * found by the type's version, which fixes the owner's type. */
            fb->index = (uint32_t)offsetof(PyObject, ob_type);
            fb->type_version = tp_version;
            specialize(instr, ATTR_KIND(ATTR_SLOT_POINTER));
            return 0;
        case OTHER_SLOT:
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_NON_OBJECT_SLOT);
            return -1;
        case MUTABLE:
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_MUTABLE_CLASS);
            return -1;
        case GETSET_OVERRIDDEN:
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OVERRIDDEN);
            return -1;
        case GETATTRIBUTE_IS_PYTHON_FUNCTION:
        {
            assert(Py_IS_TYPE(descr, &PyFunction_Type));
            if (!_PySpec_FunctionCheckArgs(descr, 2, IR_FAMILY_GetAttr)) {
                return -1;
            }
            if (method) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_METHOD);
                return -1;
            }
            uint32_t version = _PySpec_FunctionGetVersion(descr, IR_FAMILY_GetAttr);
            if (version == 0) {
                return -1;
            }
            /* Don't specialize if PEP 523 is active */
            if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET())) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OTHER);
                return -1;
            }
            #ifdef Py_GIL_DISABLED
            if (!_PyObject_HasDeferredRefcount(descr)) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED);
                return -1;
            }
            #endif
            fb->func_version = version;
            fb->class_value = _PyValueGuarded_FromBorrow(PyValue_FromObjectBorrow(descr));
            fb->type_version = tp_version;
            specialize(instr, ATTR_KIND(ATTR_GETATTRIBUTE_OVERRIDDEN));
            return 0;
        }
        case BUILTIN_CLASSMETHOD:
        case PYTHON_CLASSMETHOD:
        case NON_OVERRIDING:
            if (shadowed) {
                goto try_instance;
            }
            return -1;
        case INLINE_VALUE:
        case NON_DESCRIPTOR:
            if (shadowed) {
                goto try_instance;
            }
            if (!method) {
                if (specialize_attr_loadclassattr(owner, instr, name,
                                                  PyValue_Borrow(descriptor),
                                                  tp_version, kind, false,
                                                  shared_keys_version)) {
                    return 0;
                }
            }
            return -1;
        case ABSENT:
            if (shadowed) {
                goto try_instance;
            }
            // The row reports "none" and the macro backs off
            return 0;
    }
    Py_UNREACHABLE();
try_instance:
    if (specialize_dict_access(owner, instr, type, kind, name, tp_version,
                               IR_FAMILY_GetAttr, ATTR_KIND(ATTR_INSTANCE_VALUE), ATTR_KIND(ATTR_WITH_HINT)))
    {
        return 0;
    }
    return -1;
}

static int
specialize_instance_load_attr(PyObject* owner, _PyInstr *instr, PyObject* name,
                              bool method)
{
    // 0 is not a valid version
    PyValue descr = PyValue_NULL;
    unsigned int tp_version = 0;
    PyTypeObject *type = Py_TYPE(owner);
    // Read the type version before the keys version, we could have a concurrent
    // modification of the split keys in which case we update the keys version and
    // then the type version, this ensures we will still deopt if that happens.
    DescriptorClassification kind = analyze_descriptor_load(type, name, &descr, &tp_version);
    uint32_t shared_keys_version = 0;
    bool shadowed = instance_has_key(owner, name, &shared_keys_version);
    int result = do_specialize_instance_load_attr(owner, instr, name, method, shadowed, shared_keys_version, kind, descr, tp_version);
    PyValue_XCLOSE(descr);
    return result;
}

/* Specialize the site of a GetAttr (method false) or GetMethod (true) word for
 * the attribute name of owner_st, reporting the kind found in attr_collect. */
static void
attr_specialize(PyValueBorrow owner_st, _PyInstr *instr, PyObject *name,
                bool method)
{
    assert(ENABLE_SPECIALIZATION);
    if (!PyValue_IsObject(owner_st)) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OTHER);
        unspecialize(instr);
        return;
    }
    PyObject *owner = PyValue_AsKnownObjectBorrow(owner_st);
    PyTypeObject *type = Py_TYPE(owner);
    PyValue proof = PyValue_NULL;
    unsigned int version;
    int eligible = _PyType_TryLookupValueNoAlloc(type, name, &proof, &version);
    PyValue_XCLOSE(proof);
    if (eligible != 1) {
        unspecialize(instr);
        return;
    }
    if (PyType_Check(owner)) {
        eligible = _PyType_TryLookupValueNoAlloc((PyTypeObject *)owner, name, &proof, &version);
        PyValue_XCLOSE(proof);
        if (eligible != 1) {
            unspecialize(instr);
            return;
        }
    }
    _PySpec_FbBegin(instr);
    bool fail;
    if (!_PyType_IsReady(type)) {
        // We *might* not really need this check, but we inherited it from
        // PyObject_GenericGetAttr and friends... and this way we still do the
        // right thing if someone forgets to call PyType_Ready(type):
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OTHER);
        fail = true;
    }
    else if (PyModule_CheckExact(owner)) {
        fail = specialize_module_load_attr(owner, instr, name);
    }
    else if (PyType_Check(owner)) {
        fail = specialize_class_load_attr(owner, instr, name, method);
    }
    else {
        fail = specialize_instance_load_attr(owner, instr, name, method);
    }

    if (fail) {
        unspecialize(instr);
    }
}

/* Specialize the site of an AttrWrite word for the attribute name of
 * owner_st, reporting the kind found in attr_collect. */
static void
attr_specialize_store(PyValueBorrow owner_st, _PyInstr *instr, PyObject *name)
{
    assert(ENABLE_SPECIALIZATION);
    PyValue descr = PyValue_NULL;
    _PyFbAttr *fb = NULL;
    if (!PyValue_IsObject(owner_st)) {
        SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_OTHER);
        unspecialize(instr);
        return;
    }
    PyObject *owner = PyValue_AsKnownObjectBorrow(owner_st);
    PyTypeObject *type = Py_TYPE(owner);
    PyValue proof = PyValue_NULL;
    unsigned int version;
    int eligible = _PyType_TryLookupValueNoAlloc(type, name, &proof, &version);
    PyValue_XCLOSE(proof);
    if (eligible != 1) {
        unspecialize(instr);
        return;
    }
    fb = (_PyFbAttr *)_PySpec_FbBegin(instr);
    if (!_PyType_IsReady(type)) {
        // We *might* not really need this check, but we inherited it from
        // PyObject_GenericSetAttr and friends... and this way we still do the
        // right thing if someone forgets to call PyType_Ready(type):
        SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_OTHER);
        goto fail;
    }
    if (PyModule_CheckExact(owner)) {
        SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_OVERRIDDEN);
        goto fail;
    }
    unsigned int tp_version = 0;
    DescriptorClassification kind = analyze_descriptor_store(type, name, &descr, &tp_version);
    if (tp_version == 0) {
        goto fail;
    }
    PyObject *descr_o = PyValue_IsObject(descr) ? PyValue_AsKnownObjectBorrow(descr) : NULL;
    assert(!PyValue_IsNull(descr) || kind == ABSENT || kind == GETSET_OVERRIDDEN);
    switch(kind) {
        case OVERRIDING:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR);
            goto fail;
        case METHOD:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_METHOD);
            goto fail;
        case PROPERTY:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_PROPERTY);
            goto fail;
        case OBJECT_SLOT:
        {
            PyMemberDescrObject *member = (PyMemberDescrObject *)descr_o;
            struct PyMemberDef *dmem = member->d_member;
            Py_ssize_t offset = dmem->offset;
            if (!PyObject_TypeCheck(owner, member->d_common.d_type)) {
                SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_EXPECTED_ERROR);
                goto fail;
            }
            if (dmem->flags & _Py_AFTER_ITEMS) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_SLOT_AFTER_ITEMS);
                goto fail;
            }
            if (dmem->flags & Py_READONLY) {
                SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_READ_ONLY);
                goto fail;
            }
            if (offset != (uint32_t)offset) {
                SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_OUT_OF_RANGE);
                goto fail;
            }
            assert(dmem->type == _Py_T_VALUE_EX);
            assert(offset > 0);
            fb->index = (uint32_t)offset;
            fb->type_version = tp_version;
            specialize(instr, ATTR_KIND(ATTR_STORE_SLOT));
            goto success;
        }
        case DUNDER_CLASS:
        case POINTER_SLOT:
        case OTHER_SLOT:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_NON_OBJECT_SLOT);
            goto fail;
        case MUTABLE:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_MUTABLE_CLASS);
            goto fail;
        case GETATTRIBUTE_IS_PYTHON_FUNCTION:
        case GETSET_OVERRIDDEN:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_OVERRIDDEN);
            goto fail;
        case BUILTIN_CLASSMETHOD:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD_OBJ);
            goto fail;
        case PYTHON_CLASSMETHOD:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_CLASS_METHOD_OBJ);
            goto fail;
        case NON_OVERRIDING:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_CLASS_ATTR_DESCRIPTOR);
            goto fail;
        case INLINE_VALUE:
        case NON_DESCRIPTOR:
            SPECIALIZATION_FAIL(IR_FAMILY_AttrWrite, SPEC_FAIL_ATTR_CLASS_ATTR_SIMPLE);
            goto fail;
        case ABSENT:
            if (specialize_dict_access(owner, instr, type, kind, name, tp_version,
                                       IR_FAMILY_AttrWrite, ATTR_KIND(ATTR_STORE_INSTANCE_VALUE),
                                       ATTR_KIND(ATTR_STORE_HINT))) {
                goto success;
            }
    }
fail:
    PyValue_XCLOSE(descr);
    unspecialize(instr);
    return;
success:
    PyValue_XCLOSE(descr);
    return;
}

/* Each LOAD_ATTR handler the specializer can nominate, the arm of the
 * register families that replaces it and the position of that arm among the
 * cases of classify_getattr (GetAttr words) or classify_getmethod (GetMethod
 * words); -1 where the family has no such arm.  The last case of each row is
 * "none".  A nomination of a handler without an arm (a getset in method
 * position) is "none": the site stays generic. */
typedef enum {
    ATTR_FAMILY_GETATTR,
    ATTR_FAMILY_GETMETHOD,
    ATTR_FAMILY_SETATTR,
} attr_family;

typedef struct {
    int kind;
    int arm;
    int getattr_case;
    int getmethod_case;
    int setattr_case;
} attr_arm;

static const attr_arm attr_arms[] = {
    {ATTR_INSTANCE_VALUE, ROP_HANDLER_GetAttr_Instance, 0, -1, -1},
    {ATTR_SHAPE, ROP_HANDLER_GetAttr_Shape, 1, -1, -1},
    {ATTR_MODULE, ROP_HANDLER_GetAttr_Module, 2, -1, -1},
    {ATTR_WITH_HINT, ROP_HANDLER_GetAttr_Hint, 3, -1, -1},
    {ATTR_SLOT, ROP_HANDLER_GetAttr_ValueSlot, 4, -1, -1},
    {ATTR_SLOT_POINTER, ROP_HANDLER_GetAttr_PointerSlot, 5, -1, -1},
    {ATTR_CLASS, ROP_HANDLER_GetAttr_Class, 6, -1, -1},
    {ATTR_CLASS_WITH_METACLASS_CHECK, ROP_HANDLER_GetAttr_Class, 6, -1, -1},
    {ATTR_NONDESCRIPTOR_WITH_VALUES, ROP_HANDLER_GetAttr_NonDescriptorValues, 7, -1, -1},
    {ATTR_NONDESCRIPTOR_NO_DICT, ROP_HANDLER_GetAttr_NonDescriptorNoDict, 8, -1, -1},
    {ATTR_GETSET, ROP_HANDLER_GetAttr_GetSet, 9, -1, -1},
    {ATTR_PROPERTY, ROP_HANDLER_GetAttr_Property, 10, -1, -1},
    {ATTR_GETATTRIBUTE_OVERRIDDEN, ROP_HANDLER_GetAttr_GetattributeOverridden, 11, -1, -1},
    {ATTR_METHOD_WITH_VALUES, ROP_HANDLER_GetMethod_MethodValues, -1, 0, -1},
    {ATTR_METHOD_NO_DICT, ROP_HANDLER_GetMethod_NoDict, -1, 1, -1},
    {ATTR_METHOD_LAZY_DICT, ROP_HANDLER_GetMethod_LazyDict, -1, 2, -1},
    {ATTR_CLASSMETHOD, ROP_HANDLER_GetMethod_ClassMethod, -1, 3, -1},
    {ATTR_MODULE, ROP_HANDLER_GetMethod_Module, -1, 4, -1},
    {ATTR_STORE_INSTANCE_VALUE, ROP_HANDLER_AttrWrite_Instance, -1, -1, 0},
    {ATTR_STORE_SHAPE, ROP_HANDLER_AttrWrite_Shape, -1, -1, 1},
    {ATTR_STORE_SHAPE_ADD, ROP_HANDLER_AttrWrite_ShapeAdd, -1, -1, 2},
    {ATTR_STORE_HINT, ROP_HANDLER_AttrWrite_Hint, -1, -1, 3},
    {ATTR_STORE_SLOT, ROP_HANDLER_AttrWrite_Slot, -1, -1, 4},
};

static int
attr_case_of(const attr_arm *a, attr_family family)
{
    switch (family) {
        case ATTR_FAMILY_GETATTR: return a->getattr_case;
        case ATTR_FAMILY_GETMETHOD: return a->getmethod_case;
        case ATTR_FAMILY_SETATTR: return a->setattr_case;
    }
    Py_UNREACHABLE();
}

static const attr_arm *
attr_arm_of(int kind, attr_family family)
{
    for (size_t i = 0; i < Py_ARRAY_LENGTH(attr_arms); i++) {
        const attr_arm *a = &attr_arms[i];
        if (a->kind == kind && attr_case_of(a, family) >= 0) {
            return a;
        }
    }
    return NULL;
}

/* Put back the payload of an entry, keeping its header: the counter and
 * the state belong to the adaptation. */
static void
attr_restore_entry(_PyFbAttr *fb, const _PyFbAttr *before)
{
    memcpy((char *)fb + sizeof(_PyFbHeader),
           (const char *)before + sizeof(_PyFbHeader),
           sizeof(_PyFbAttr) - sizeof(_PyFbHeader));
}

/* Keep a site's poly table compact when upgrading a type from Shape to
 * Instance (so one type with multiple shapes uses a single row) and strip any
 * PolyInstance bookkeeping rows added by _PyRop_Install(). */
static void
fb_normalize_instance_poly(_PyInstr *site, _PyFbAttr *fb, int arm)
{
    _PyFbHeader *h = &fb->h;
    if (h->poly == 0 || h->state == FB_MEGA) {
        return;
    }
    _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(site), h);
    bool has_other_live_type = false;
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        if (poly->handler[i] == ROP_HANDLER_GetAttr_PolyInstance) {
            continue;
        }
        if (poly->type_version[i] != 0 && poly->type_version[i] != fb->type_version) {
#ifndef Py_GIL_DISABLED
            if (_PyType_LookupByVersion(poly->type_version[i]) == NULL) {
                continue;
            }
#endif
            has_other_live_type = true;
            break;
        }
    }
    int dst = 0;
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        if (poly->handler[i] == ROP_HANDLER_GetAttr_PolyInstance) {
            continue;
        }
#ifndef Py_GIL_DISABLED
        if (poly->type_version[i] != 0 &&
            poly->type_version[i] != fb->type_version &&
            _PyType_LookupByVersion(poly->type_version[i]) == NULL)
        {
            continue;
        }
#endif
        if (has_other_live_type &&
            arm == ROP_HANDLER_GetAttr_Instance &&
            poly->handler[i] == ROP_HANDLER_GetAttr_Shape &&
            poly->type_version[i] == fb->type_version &&
            poly->index[i] == fb->index)
        {
            poly->handler[i] = (uint16_t)ROP_HANDLER_GetAttr_Instance;
            poly->aux[i] = 0;
            poly->payload[i].read_kind = 0;
        }
        else if (has_other_live_type &&
                 arm == ROP_HANDLER_AttrWrite_Instance &&
                 (poly->handler[i] == ROP_HANDLER_AttrWrite_Shape ||
                  poly->handler[i] == ROP_HANDLER_AttrWrite_ShapeAdd) &&
                 poly->type_version[i] == fb->type_version &&
                 poly->index[i] == fb->index)
        {
            poly->handler[i] = (uint16_t)ROP_HANDLER_AttrWrite_Instance;
            poly->aux[i] = 0;
            poly->payload[i].read_kind = 0;
        }
        if (dst != i) {
            poly->type_version[dst] = poly->type_version[i];
            poly->aux[dst] = poly->aux[i];
            poly->index[dst] = poly->index[i];
            poly->payload[dst] = poly->payload[i];
            poly->handler[dst] = poly->handler[i];
        }
        dst++;
    }
    for (int i = dst; i < FB_POLY_SIZE; i++) {
        poly->type_version[i] = 0;
        poly->aux[i] = 0;
        poly->index[i] = 0;
        poly->payload[i] = (_PyFbPayload){0};
        poly->handler[i] = 0;
    }
}

static int
attr_classify(PyValueBorrow owner, _PyInstr *site, _PyFbAttr *fb,
              PyObject *name, attr_family family, _PyAttrRecipe *recipe)
{
    assert(attr_collect == NULL);
    attr_nomination nominated = {0};
    /* The attribute specializer writes its findings into the entry as it
     * goes, and an arm reads the entry.  A classification that installs
     * nothing must leave the entry as the site's arm expects it. */
    _PyFbAttr before = *fb;
    attr_collect = &nominated;
    if (family == ATTR_FAMILY_SETATTR) {
        attr_specialize_store(owner, site, name);
    }
    else {
        attr_specialize(owner, site, name, family == ATTR_FAMILY_GETMETHOD);
    }
    attr_collect = NULL;
    // The last case of each row is "none"
    int none = family == ATTR_FAMILY_GETATTR ? 12 : 5;
    const attr_arm *chosen = attr_arm_of(nominated.kind, family);
    if (chosen == NULL) {
        attr_restore_entry(fb, &before);
        return none;
    }
    if (chosen->arm == ROP_HANDLER_GetAttr_Instance ||
        chosen->arm == ROP_HANDLER_GetAttr_Shape ||
        chosen->arm == ROP_HANDLER_AttrWrite_Instance)
    {
        fb_normalize_instance_poly(site, fb, chosen->arm);
    }
    // The first poly observation saves what the entry described before
    _PySpec_FbRecord(site, (_PyFbHeader *)fb, chosen->arm);
    int kind = attr_case_of(chosen, family);
    bool admitted;
    switch (chosen->arm) {
        case ROP_HANDLER_GetAttr_Instance:
            admitted = _PyAttr_AdmittedInstanceSlot(fb, recipe);
            break;
        case ROP_HANDLER_GetAttr_Shape:
            admitted = _PyAttr_AdmittedShape(fb, recipe);
            break;
        case ROP_HANDLER_AttrWrite_Instance:
        case ROP_HANDLER_AttrWrite_Hint:
        case ROP_HANDLER_AttrWrite_Slot:
            admitted = _PyAttr_AdmittedInstanceSlot(fb, recipe);
            break;
        case ROP_HANDLER_AttrWrite_Shape:
        case ROP_HANDLER_AttrWrite_ShapeAdd:
            admitted = _PyAttr_AdmittedStoreShape(fb, recipe);
            break;
        case ROP_HANDLER_GetMethod_MethodValues:
            admitted = _PyAttr_AdmittedMethod(fb, recipe);
            break;
        default:
            admitted = _PyAttr_AdmittedRecipe(fb, recipe);
            break;
    }
    if (!admitted) {
        attr_restore_entry(fb, &before);
        return none;
    }
    return kind;
}

int
_PyAttr_ClassifyGetAttr(PyValueBorrow owner, _PyInstr *site, _PyFbAttr *fb,
                        PyObject *name, _PyAttrRecipe *recipe)
{
    return attr_classify(owner, site, fb, name, ATTR_FAMILY_GETATTR, recipe);
}

int
_PyAttr_ClassifyGetMethod(PyValueBorrow owner, _PyInstr *site, _PyFbAttr *fb,
                          PyObject *name, _PyAttrRecipe *recipe)
{
    return attr_classify(owner, site, fb, name, ATTR_FAMILY_GETMETHOD, recipe);
}

int
_PyAttr_ClassifySetAttr(PyValueBorrow owner, _PyInstr *site, _PyFbAttr *fb,
                        PyObject *name, _PyAttrRecipe *recipe)
{
    return attr_classify(owner, site, fb, name, ATTR_FAMILY_SETATTR, recipe);
}

bool
_PyAttr_PolyShapeReady(_PyInstr *site, const _PyFbAttr *fb)
{
    return _PySpec_FbShapeReadSet(site, (_PyFbHeader *)fb) != 0;
}

PyAPI_FUNC(bool)
_PyAttr_PolyInstanceReady(_PyInstr *site, const _PyFbAttr *fb)
{
    const _PyFbHeader *h = &fb->h;
    if (h->state != FB_POLY || h->poly == 0) {
        return false;
    }
    const _PyFbPoly *poly = _PyFb_PolyOf(_PySpec_FbBlock(site), h);
    uint32_t seen[FB_POLY_SIZE];
    uint32_t seen_index[FB_POLY_SIZE];
    int distinct = 0;
    for (int i = 0; i < FB_POLY_SIZE && poly->handler[i] != 0; i++) {
        int op = poly->handler[i];
        if (op == ROP_HANDLER_GetAttr_PolyInstance) {
            continue;
        }
        if ((op != ROP_HANDLER_GetAttr_Shape &&
             op != ROP_HANDLER_GetAttr_Instance) ||
            poly->type_version[i] == 0)
        {
            return false;
        }
#ifndef Py_GIL_DISABLED
        if (poly->type_version[i] != fb->type_version &&
            _PyType_LookupByVersion(poly->type_version[i]) == NULL)
        {
            continue;
        }
#endif
        int found = -1;
        for (int j = 0; j < distinct; j++) {
            if (seen[j] == poly->type_version[i]) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            if (seen_index[found] != poly->index[i]) {
                return false;
            }
        }
        else {
            seen[distinct] = poly->type_version[i];
            seen_index[distinct] = poly->index[i];
            distinct++;
        }
    }
    return distinct >= 2;
}

bool
_PyAttr_PolyMethodReady(_PyInstr *site, const _PyFbAttr *fb)
{
    return _PySpec_FbMethodPolySet(site, (_PyFbHeader *)fb) != 0;
}

#ifdef Py_STATS
static int
load_attr_fail_kind(DescriptorClassification kind)
{
    switch (kind) {
        case OVERRIDING:
            return SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR;
        case METHOD:
            return SPEC_FAIL_ATTR_METHOD;
        case PROPERTY:
            return SPEC_FAIL_ATTR_PROPERTY;
        case OBJECT_SLOT:
            return SPEC_FAIL_ATTR_OBJECT_SLOT;
        case POINTER_SLOT:
        case OTHER_SLOT:
            return SPEC_FAIL_ATTR_NON_OBJECT_SLOT;
        case DUNDER_CLASS:
            return SPEC_FAIL_OTHER;
        case MUTABLE:
            return SPEC_FAIL_ATTR_MUTABLE_CLASS;
        case GETSET_OVERRIDDEN:
        case GETATTRIBUTE_IS_PYTHON_FUNCTION:
            return SPEC_FAIL_OVERRIDDEN;
        case BUILTIN_CLASSMETHOD:
            return SPEC_FAIL_ATTR_BUILTIN_CLASS_METHOD;
        case PYTHON_CLASSMETHOD:
            return SPEC_FAIL_ATTR_CLASS_METHOD_OBJ;
        case NON_OVERRIDING:
            return SPEC_FAIL_ATTR_NON_OVERRIDING_DESCRIPTOR;
        case INLINE_VALUE:
        case NON_DESCRIPTOR:
            return SPEC_FAIL_ATTR_NOT_DESCRIPTOR;
        case ABSENT:
            return SPEC_FAIL_ATTR_INSTANCE_ATTRIBUTE;
    }
    Py_UNREACHABLE();
}
#endif   // Py_STATS

static int
specialize_class_load_attr(PyObject *owner, _PyInstr *instr,
                             PyObject *name, bool method)
{
    assert(PyType_Check(owner));
    PyTypeObject *cls = (PyTypeObject *)owner;
    _PyFbAttr *fb = instr_entry(instr);
    if (_PyType_VALUE_SLOT(Py_TYPE(cls), getattro) != _Py_type_getattro_value) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_METACLASS_OVERRIDDEN);
        return -1;
    }
    unsigned int meta_version = 0;
    PyValue metadescriptor = PyValue_NULL;
    if (_PyType_TryLookupValueNoAlloc(Py_TYPE(cls), name, &metadescriptor, &meta_version) != 1) {
        return -1;
    }
    DescriptorClassification metakind = classify_descriptor(metadescriptor, false);
    PyValue_XCLOSE(metadescriptor);
    switch (metakind) {
        case METHOD:
        case INLINE_VALUE:
        case NON_DESCRIPTOR:
        case NON_OVERRIDING:
        case BUILTIN_CLASSMETHOD:
        case PYTHON_CLASSMETHOD:
        case ABSENT:
            break;
        default:
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_METACLASS_ATTRIBUTE);
            return -1;
    }
    PyValue descriptor = PyValue_NULL;
    DescriptorClassification kind = 0;
    unsigned int tp_version = 0;
    kind = analyze_descriptor_load(cls, name, &descriptor, &tp_version);
    PyObject *descr = PyValue_IsObject(descriptor) ? PyValue_AsKnownObjectBorrow(descriptor) : NULL;
    if (tp_version == 0) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_VERSIONS);
        PyValue_XCLOSE(descriptor);
        return -1;
    }
    bool metaclass_check = false;
    if ((Py_TYPE(cls)->tp_flags & Py_TPFLAGS_IMMUTABLETYPE) == 0) {
        metaclass_check = true;
        if (meta_version == 0) {
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_VERSIONS);
            PyValue_XCLOSE(descriptor);
            return -1;
        }
    }
    int opcode = metaclass_check ? ATTR_KIND(ATTR_CLASS_WITH_METACLASS_CHECK)
                                    : ATTR_KIND(ATTR_CLASS);
    switch (kind) {
        case MUTABLE:
            // special case for enums which has Py_TYPE(descr) == cls
            // so guarding on type version is sufficient
            if (Py_TYPE(descr) != cls) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_MUTABLE_CLASS);
                PyValue_XCLOSE(descriptor);
                return -1;
            }
            if (Py_TYPE(descr)->tp_descr_get || Py_TYPE(descr)->tp_descr_set) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_OVERRIDING_DESCRIPTOR);
                PyValue_XCLOSE(descriptor);
                return -1;
            }
            _Py_FALLTHROUGH;
        case METHOD:
        case NON_DESCRIPTOR:
        case INLINE_VALUE:
#ifdef Py_GIL_DISABLED
            if (descr != NULL) {
                maybe_enable_deferred_ref_count(descr);
            }
#endif
            break;
        case PYTHON_CLASSMETHOD: {
#ifdef Py_GIL_DISABLED
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OTHER);
            PyValue_XCLOSE(descriptor);
            return -1;
#else
            if (!method || Py_TYPE(cls) != &PyType_Type) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_CLASS_METHOD_OBJ);
                PyValue_XCLOSE(descriptor);
                return -1;
            }
            assert(Py_IS_TYPE(descr, &PyClassMethod_Type));
            PyObject *target = _PyClassMethod_GetFunc(descr);
            if (target == NULL || !Py_IS_TYPE(target, &PyFunction_Type)) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_CLASS_METHOD_OBJ);
                PyValue_XCLOSE(descriptor);
                return -1;
            }
            opcode = ATTR_KIND(ATTR_CLASSMETHOD);
            break;
#endif
        }
#ifdef Py_STATS
        case ABSENT:
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_EXPECTED_ERROR);
            PyValue_XCLOSE(descriptor);
            return -1;
#endif
        default:
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, load_attr_fail_kind(kind));
            PyValue_XCLOSE(descriptor);
            return -1;
    }
    fb->class_value = _PyValueGuarded_FromBorrow(PyValue_Borrow(descriptor));
    fb->class_version = tp_version;
    if (metaclass_check) {
        fb->type_version = meta_version;
    }
    specialize(instr, opcode);
    PyValue_XCLOSE(descriptor);
    return 0;
}

// Please collect stats carefully before and after modifying. A subtle change
// can cause a significant drop in cache hits. A possible test is
// python.exe -m test_typing test_re test_dis test_zlib.
static int
specialize_attr_loadclassattr(PyObject *owner, _PyInstr *instr,
                              PyObject *name, PyValueBorrow descriptor,
                              unsigned int tp_version,
                              DescriptorClassification kind, bool is_method,
                              uint32_t shared_keys_version)
{
    _PyFbAttr *fb = instr_entry(instr);
    PyTypeObject *owner_cls = Py_TYPE(owner);

    assert(!PyValue_IsNull(descriptor));
    assert((is_method && kind == METHOD) ||
           (!is_method && (kind == NON_DESCRIPTOR || kind == INLINE_VALUE)));

    #ifdef Py_GIL_DISABLED
    if (PyValue_IsObject(descriptor) &&
        !_PyObject_HasDeferredRefcount(PyValue_AsKnownObjectBorrow(descriptor))) {
        SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_DESCR_NOT_DEFERRED);
        return 0;
    }
    #endif

    int opcode;
    unsigned long tp_flags = PyType_GetFlags(owner_cls);
    if (tp_flags & Py_TPFLAGS_INLINE_VALUES) {
        #ifndef Py_GIL_DISABLED
        assert(_PyDictKeys_StringLookup(
                   ((PyHeapTypeObject *)owner_cls)->ht_cached_keys, name) < 0);
        #endif
        if (shared_keys_version == 0) {
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_VERSIONS);
            return 0;
        }
        opcode = is_method ? ATTR_KIND(ATTR_METHOD_WITH_VALUES) : ATTR_KIND(ATTR_NONDESCRIPTOR_WITH_VALUES);
    }
    else {
        Py_ssize_t dictoffset;
        if (tp_flags & Py_TPFLAGS_MANAGED_DICT) {
            dictoffset = MANAGED_DICT_OFFSET;
        }
        else {
            dictoffset = owner_cls->tp_dictoffset;
            if (dictoffset < 0 || dictoffset > INT32_MAX) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_OUT_OF_RANGE);
                return 0;
            }
        }
        if (dictoffset == 0) {
            opcode = is_method ? ATTR_KIND(ATTR_METHOD_NO_DICT) : ATTR_KIND(ATTR_NONDESCRIPTOR_NO_DICT);
        }
        else if (is_method) {
            PyObject **addr = (PyObject **)((char *)owner + dictoffset);
            PyObject *dict = FT_ATOMIC_LOAD_PTR_ACQUIRE(*addr);
            if (dict) {
                SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_NOT_MANAGED_DICT);
                return 0;
            }
            /* Feedback fields are unsigned, so we offset the dictoffset by
             * MANAGED_DICT_OFFSET.
             * We do the reverse offset in ATTR_KIND(ATTR_METHOD_LAZY_DICT) */
            fb->dictoffset = (uint32_t)(dictoffset - MANAGED_DICT_OFFSET);
            opcode = ATTR_KIND(ATTR_METHOD_LAZY_DICT);
        }
        else {
            SPECIALIZATION_FAIL(IR_FAMILY_GetAttr, SPEC_FAIL_ATTR_CLASS_ATTR_SIMPLE);
            return 0;
        }
    }
    /* The class or an MRO base owns this non-owning payload. Type mutation
     * invalidates the receiver's version before releasing that owner. Adding
     * an absent shared instance key also invalidates its owning type first.
     * A hit must acquire its result before receiver retirement can reenter. */
    fb->type_version = tp_version;
    fb->class_value = _PyValueGuarded_FromBorrow(descriptor);
    specialize(instr, opcode);
    return 1;
}

/* Evidence for GlobalRead (Python/register_ops/names.rop): which arm the
 * site's name calls for, and its recipe.  The entry takes the versions and
 * the index only when an arm is nominated.  Both dictionaries are watched, so
 * that a write to a global or a builtin invalidates the keys version. */
enum { GLOBAL_MODULE, GLOBAL_BUILTIN, GLOBAL_NONE };

static int
global_classify_lock_held(PyObject *globals, PyObject *builtins, _PyFbGlobal *fb,
                          PyObject *name, _PyGlobalRecipe *recipe)
{
    PyValue value = PyValue_NULL;
    assert(PyUnicode_CheckExact(name));
    int result = GLOBAL_NONE;
    if (!PyDict_CheckExact(globals)) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_LOAD_GLOBAL_NON_DICT);
        goto done;
    }
    PyDictKeysObject * globals_keys = ((PyDictObject *)globals)->ma_keys;
    if (globals_keys->dk_kind != DICT_KEYS_UNICODE) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_LOAD_GLOBAL_NON_STRING_OR_SPLIT);
        goto done;
    }
    Py_ssize_t index = _PyDict_LookupIndexAndOwnedValue((PyDictObject *)globals, name, &value);
    if (index == DKIX_ERROR) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_EXPECTED_ERROR);
        goto done;
    }
    if (PyValue_IsObject(value) &&
        PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(value))) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_ATTR_MODULE_LAZY_VALUE);
        goto done;
    }
    PyInterpreterState *interp = _PyInterpreterState_GET();
    if (index != DKIX_EMPTY) {
        uint32_t keys_version = _PyDict_GetKeysVersionForCurrentState(
                interp, (PyDictObject*) globals);
        if (keys_version == 0) {
            SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_OUT_OF_VERSIONS);
            goto done;
        }
        PyDict_Watch(MODULE_WATCHER_ID, globals);
        fb->index = (uint32_t)index;
        fb->globals_version = keys_version;
        fb->builtins_version = 0;
        result = GLOBAL_MODULE;
        goto done;
    }
    if (!PyDict_CheckExact(builtins)) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_LOAD_GLOBAL_NON_DICT);
        goto done;
    }
    PyDictKeysObject * builtin_keys = ((PyDictObject *)builtins)->ma_keys;
    if (builtin_keys->dk_kind != DICT_KEYS_UNICODE) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_LOAD_GLOBAL_NON_STRING_OR_SPLIT);
        goto done;
    }
    assert(PyValue_IsNull(value));
    index = _PyDict_LookupIndexAndOwnedValue((PyDictObject *)builtins, name, &value);
    if (index == DKIX_ERROR) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_EXPECTED_ERROR);
        goto done;
    }
    if (PyValue_IsObject(value) &&
        PyLazyImport_CheckExact(PyValue_AsKnownObjectBorrow(value))) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_ATTR_MODULE_LAZY_VALUE);
        goto done;
    }
    if (index == DKIX_EMPTY) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_EXPECTED_ERROR);
        goto done;
    }
    uint32_t globals_version = _PyDict_GetKeysVersionForCurrentState(
            interp, (PyDictObject*) globals);
    if (globals_version == 0) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_OUT_OF_VERSIONS);
        goto done;
    }
    PyDict_Watch(MODULE_WATCHER_ID, globals);
    uint32_t builtins_version = _PyDict_GetKeysVersionForCurrentState(
            interp, (PyDictObject*) builtins);
    if (builtins_version == 0) {
        SPECIALIZATION_FAIL(IR_FAMILY_GlobalRead, SPEC_FAIL_OUT_OF_VERSIONS);
        goto done;
    }
    PyDict_Watch(MODULE_WATCHER_ID, builtins);
    fb->index = (uint32_t)index;
    fb->globals_version = globals_version;
    fb->builtins_version = builtins_version;
    result = GLOBAL_BUILTIN;
done:
    PyValue_XCLOSE(value);
    if (result == GLOBAL_MODULE) {
        (void)_PyGlobal_AdmittedModule(fb, recipe);
    }
    else if (result == GLOBAL_BUILTIN) {
        (void)_PyGlobal_AdmittedBuiltin(fb, recipe);
    }
    return result;
}

int
_PyGlobal_Classify(_PyInterpreterFrame *frame, _PyInstr *site,
                   _PyFbGlobal *fb, PyObject *name, _PyGlobalRecipe *recipe)
{
    (void)site;
    PyObject *globals = frame->f_globals;
    PyObject *builtins = _PyFrame_GetBuiltins(frame);
    int result;
#ifdef Py_GIL_DISABLED
    if (PyMutex_IsLocked(&globals->ob_mutex) || PyMutex_IsLocked(&builtins->ob_mutex)) {
        // Skip specialization if either dictionary is locked to avoid lock
        // contention.
        return GLOBAL_NONE;
    }
#endif
    Py_BEGIN_CRITICAL_SECTION2(globals, builtins);
    result = global_classify_lock_held(globals, builtins, fb,
                                       name, recipe);
    Py_END_CRITICAL_SECTION2();
    return result;
}

/* Whether func takes exactly argcount positional arguments, with a frame to
 * push (_PySpec_FunctionCheckArgs without the statistics) */
static bool
function_pushes_frame(PyObject *func, int argcount)
{
    PyFunctionObject *f = (PyFunctionObject *)func;
    PyCodeObject *code = (PyCodeObject *)f->func_code;
    return f->vectorcall == _PyFunction_Vectorcall &&
        _PySpec_FunctionSignature(code) == SIMPLE_SIGNATURE &&
        code->co_argcount == argcount && _PySpec_PrepareFunctionForInline(code);
}

/* A necessary condition of _PyAttr_FrameTarget finding a function, cheap
 * enough for every execution of the generic load.  It mirrors
 * analyze_descriptor_load and may accept more than it, never fewer:
 * - a type whose tp_getattro is slot_tp_getattro has a Python
 *   __getattribute__ and no __getattr__, and is accepted without a lookup;
 * - a type that keeps the __getattr__ hook has a target in no case, for
 *   analyze_descriptor_load takes neither a property nor a Python
 *   __getattribute__ beside a __getattr__.  The hook is installed on every
 *   type that defines either name and reduces itself at its first call, so
 *   the type cache's answer for __getattr__ decides: a value rejects, and
 *   anything else (not yet cached, or absent) accepts;
 * - any other type must read attributes with the generic value getattr
 *   (else GETSET_OVERRIDDEN), and the result must be a property, which
 *   classify_descriptor takes only for exactly PyProperty_Type.  The lookup
 *   is the type cache's, borrowed: a hit that is not such a property
 *   rejects; a miss (nothing cached yet, or a name the cache does not hold)
 *   accepts and leaves the decision to the full analysis. */
bool
_PyAttr_FrameTargetPossible(PyObject *owner, PyObject *name)
{
    PyTypeObject *type = Py_TYPE(owner);
    getattrofunc slot = type->tp_getattro;
    PyValueBorrow hit;
    if (slot == _Py_slot_tp_getattr_hook) {
        return _PyTypeCache_Lookup(type, &_Py_ID(__getattr__), &hit) == 0 ||
            PyValue_IsNull(hit);
    }
    if (slot == _Py_slot_tp_getattro) {
        return true;
    }
    if (_PyType_VALUE_SLOT(type, getattro) != _PyObject_GenericGetAttrValue) {
        return false;
    }
    if (_PyTypeCache_Lookup(type, name, &hit) == 0) {
        return true;
    }
    return PyValue_IsObject(hit) &&
        Py_IS_TYPE(PyValue_AsKnownObjectBorrow(hit), &PyProperty_Type);
}

/* The function that a load of name from owner runs in a frame of its own:
 * a property's getter (getattribute false) or an overridden __getattribute__
 * (true), as GetAttr.Property and GetAttr.GetattributeOverridden run it, or
 * NULL.  The result is borrowed from the owner's type, and valid until Python
 * runs. */
PyObject *
_PyAttr_FrameTarget(PyObject *owner, PyObject *name, bool *getattribute)
{
    if (_PyInterpreterState_CallsHooked(_PyInterpreterState_GET())) {
        return NULL;
    }
    PyValue descr = PyValue_NULL;
    unsigned int tp_version = 0;
    DescriptorClassification kind =
        analyze_descriptor_load(Py_TYPE(owner), name, &descr, &tp_version);
    PyObject *target = NULL;
    if (kind == PROPERTY) {
        PyValue fget = ((_PyPropertyObject *)PyValue_AsKnownObjectBorrow(descr))->prop_get;
        if (PyValue_IsObject(fget) &&
            Py_IS_TYPE(PyValue_AsKnownObjectBorrow(fget), &PyFunction_Type) &&
            function_pushes_frame(PyValue_AsKnownObjectBorrow(fget), 1))
        {
            target = PyValue_AsKnownObjectBorrow(fget);
            *getattribute = false;
        }
    }
    else if (kind == GETATTRIBUTE_IS_PYTHON_FUNCTION &&
             function_pushes_frame(PyValue_AsKnownObjectBorrow(descr), 2))
    {
        target = PyValue_AsKnownObjectBorrow(descr);
        *getattribute = true;
    }
    PyValue_XCLOSE(descr);
    return target;
}
